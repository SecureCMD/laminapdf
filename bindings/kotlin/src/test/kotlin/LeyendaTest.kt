// SPDX-FileCopyrightText: 2026 SECURE CODE METADYNAMICS SL
// SPDX-License-Identifier: MIT
// Test of the Kotlin bindings on the desktop JVM. Usage: LeyendaTest [work directory]. Exit status 1 on failure.
import com.securecmd.leyendapdf.ActionKind
import com.securecmd.leyendapdf.Annotation
import com.securecmd.leyendapdf.AnnotationFilter
import com.securecmd.leyendapdf.BlockKind
import com.securecmd.leyendapdf.CancelToken
import com.securecmd.leyendapdf.CertificateInfo
import com.securecmd.leyendapdf.CheckResult
import com.securecmd.leyendapdf.ChunkMode
import com.securecmd.leyendapdf.ChunkOptions
import com.securecmd.leyendapdf.ContainerKind
import com.securecmd.leyendapdf.ContainerSignatureFormat
import com.securecmd.leyendapdf.ContainerSignatureLevel
import com.securecmd.leyendapdf.CommitmentType
import com.securecmd.leyendapdf.ContainerSigningOptions
import com.securecmd.leyendapdf.ContainerSigningSession
import com.securecmd.leyendapdf.applyValidationData
import com.securecmd.leyendapdf.containerValidationData
import com.securecmd.leyendapdf.createContainer
import com.securecmd.leyendapdf.prepareContainerSignature
import com.securecmd.leyendapdf.prepareContainerTimestamp
import com.securecmd.leyendapdf.Context
import com.securecmd.leyendapdf.Dither
import com.securecmd.leyendapdf.Document
import com.securecmd.leyendapdf.SignatureAppearance
import com.securecmd.leyendapdf.SignatureKeyType
import com.securecmd.leyendapdf.SignaturePages
import com.securecmd.leyendapdf.SignaturePolicy
import com.securecmd.leyendapdf.SigningOptions
import com.securecmd.leyendapdf.SigningSession
import com.securecmd.leyendapdf.ValidationNeed
import com.securecmd.leyendapdf.prepareTimestamp
import com.securecmd.leyendapdf.validationData
import com.securecmd.leyendapdf.prepareSignature
import com.securecmd.leyendapdf.signingCheck
import com.securecmd.leyendapdf.DocumentReader
import com.securecmd.leyendapdf.FieldType
import com.securecmd.leyendapdf.FileAttachmentIcon
import com.securecmd.leyendapdf.OutlineItemEdit
import com.securecmd.leyendapdf.FileState
import com.securecmd.leyendapdf.Glyphs
import com.securecmd.leyendapdf.ThinLines
import com.securecmd.leyendapdf.Fit
import com.securecmd.leyendapdf.FontType
import com.securecmd.leyendapdf.FormField
import com.securecmd.leyendapdf.FreeTextAlignment
import com.securecmd.leyendapdf.FreeTextIntent
import com.securecmd.leyendapdf.ImageSize
import com.securecmd.leyendapdf.ImageTextLines
import com.securecmd.leyendapdf.OcrPages
import com.securecmd.leyendapdf.OcrWord
import com.securecmd.leyendapdf.TextRecognizer
import com.securecmd.leyendapdf.DiffKind
import com.securecmd.leyendapdf.DiffOptions
import com.securecmd.leyendapdf.DisplayProfile
import com.securecmd.leyendapdf.EraseMode
import com.securecmd.leyendapdf.MeasureKind
import com.securecmd.leyendapdf.Overprint
import com.securecmd.leyendapdf.PageObject
import com.securecmd.leyendapdf.SnapPoint
import com.securecmd.leyendapdf.InkBlend
import com.securecmd.leyendapdf.InkShape
import com.securecmd.leyendapdf.InkShapeKind
import com.securecmd.leyendapdf.InkSnap
import com.securecmd.leyendapdf.InkStroke
import com.securecmd.leyendapdf.InkStyle
import com.securecmd.leyendapdf.InkWord
import com.securecmd.leyendapdf.LeyendaException
import com.securecmd.leyendapdf.LeyendaPdf
import com.securecmd.leyendapdf.Layers
import com.securecmd.leyendapdf.LineEnding
import com.securecmd.leyendapdf.Look
import com.securecmd.leyendapdf.Markup
import com.securecmd.leyendapdf.MarkupKind
import com.securecmd.leyendapdf.Page
import com.securecmd.leyendapdf.PageBox
import com.securecmd.leyendapdf.PageLayout
import com.securecmd.leyendapdf.PageMargins
import com.securecmd.leyendapdf.PageMode
import com.securecmd.leyendapdf.PageTemplate
import com.securecmd.leyendapdf.PixelFormat
import com.securecmd.leyendapdf.ProgressListener
import com.securecmd.leyendapdf.Quad
import com.securecmd.leyendapdf.RenderIntent
import com.securecmd.leyendapdf.RenderOptions
import com.securecmd.leyendapdf.RepairCode
import com.securecmd.leyendapdf.Revision
import com.securecmd.leyendapdf.Rgb
import com.securecmd.leyendapdf.StampImage
import com.securecmd.leyendapdf.SearchOptions
import com.securecmd.leyendapdf.Signature
import com.securecmd.leyendapdf.SignatureKind
import com.securecmd.leyendapdf.SignatureSource
import com.securecmd.leyendapdf.SignatureVerdict
import com.securecmd.leyendapdf.Stage
import com.securecmd.leyendapdf.Status
import com.securecmd.leyendapdf.StructItemKind
import com.securecmd.leyendapdf.Text
import com.securecmd.leyendapdf.TextChar
import com.securecmd.leyendapdf.TextRange
import com.securecmd.leyendapdf.TileState
import com.securecmd.leyendapdf.View
import com.securecmd.leyendapdf.ViewDrawList
import com.securecmd.leyendapdf.ViewOptions
import com.securecmd.leyendapdf.ViewTile
import com.securecmd.leyendapdf.ViewerPrefs
import com.securecmd.leyendapdf.Viewport
import com.securecmd.leyendapdf.WakeListener
import com.securecmd.leyendapdf.Xfa
import com.securecmd.leyendapdf.hit
import java.io.ByteArrayOutputStream
import java.io.File
import java.io.FileDescriptor
import java.io.IOException
import java.io.RandomAccessFile
import java.nio.ByteBuffer
import java.security.MessageDigest
import java.util.concurrent.CountDownLatch
import java.util.concurrent.Semaphore
import java.util.concurrent.TimeUnit
import java.util.concurrent.atomic.AtomicInteger
import java.util.zip.Deflater
import kotlin.concurrent.thread
import kotlin.system.exitProcess

private var failures = 0
private var checks = 0

private fun check(ok: Boolean, what: String) {
    ++checks
    if (!ok) {
        ++failures
        System.err.println("FAILED: $what")
    }
}

private inline fun expectStatus(status: Status, what: String, block: () -> Unit) {
    try {
        block()
        check(false, "$what: no exception, expected $status")
    } catch (e: LeyendaException) {
        check(e.status == status, "$what: ${e.status} (${e.message}), expected $status")
        check(!e.message.isNullOrEmpty(), "$what: exception message")
    }
}

private inline fun <reified T : Throwable> expectThrows(what: String, block: () -> Unit) {
    try {
        block()
        check(false, "$what: no exception, expected ${T::class.simpleName}")
    } catch (e: Throwable) {
        check(e is T, "$what: ${e::class.simpleName}, expected ${T::class.simpleName}")
    }
}

// ---- test documents ----------------------------------------------------------------------------------------

private fun latin1(s: String) = s.toByteArray(Charsets.ISO_8859_1)

private fun hex(b: ByteArray) = b.joinToString("") { "%02x".format(it.toInt() and 0xFF) }

// A PDF with a classic cross-reference table. Object bodies are numbered from 1; trailer entries are added.
private fun buildPdf(objects: List<ByteArray>, trailer: String): ByteArray {
    val out = ByteArrayOutputStream()
    out.write(latin1("%PDF-1.7\n%âãÏÓ\n"))
    val offsets = ArrayList<Int>()
    objects.forEachIndexed { i, body ->
        offsets += out.size()
        out.write(latin1("${i + 1} 0 obj\n"))
        out.write(body)
        out.write(latin1("\nendobj\n"))
    }
    val xref = out.size()
    val sb = StringBuilder("xref\n0 ${objects.size + 1}\n0000000000 65535 f \n")
    for (o in offsets) sb.append("%010d 00000 n \n".format(o))
    sb.append("trailer\n<< /Size ${objects.size + 1} /Root 1 0 R $trailer >>\nstartxref\n$xref\n%%EOF\n")
    out.write(latin1(sb.toString()))
    return out.toByteArray()
}

private fun stream(dict: String, data: ByteArray): ByteArray {
    val out = ByteArrayOutputStream()
    out.write(latin1("<< $dict /Length ${data.size} >>\nstream\n"))
    out.write(data)
    out.write(latin1("\nendstream"))
    return out.toByteArray()
}

// A PDF from object bodies: strings (Latin-1) or bytes (streams).
private fun pdf(vararg objects: Any, trailer: String = ""): ByteArray =
    buildPdf(objects.map { if (it is ByteArray) it else latin1(it as String) }, trailer)

private fun stream(dict: String, data: String) = stream(dict, latin1(data))

private fun zlib(data: ByteArray): ByteArray {
    val d = Deflater()
    d.setInput(data)
    d.finish()
    val out = ByteArrayOutputStream()
    val buf = ByteArray(256)
    while (!d.finished()) out.write(buf, 0, d.deflate(buf))
    d.end()
    return out.toByteArray()
}

private const val HELV = "/F1 << /Type /Font /Subtype /Type1 /BaseFont /Helvetica /Encoding /WinAnsiEncoding >>"

// Pages of 600 x 800 with the given contents; extra objects are numbered after the pages' content streams.
private fun pages(contents: List<String>, resources: String, extra: List<Any> = emptyList(), catalog: String = ""): ByteArray {
    val objects = ArrayList<Any>()
    objects += "<< /Type /Catalog /Pages 2 0 R $catalog >>"
    objects += "<< /Type /Pages /Kids [${contents.indices.joinToString(" ") { "${3 + 2 * it} 0 R" }}] /Count ${contents.size} >>"
    contents.forEachIndexed { i, c ->
        objects += "<< /Type /Page /Parent 2 0 R /MediaBox [0 0 600 800] /Contents ${4 + 2 * i} 0 R /Resources << $resources >> >>"
        objects += stream("", c)
    }
    objects.addAll(extra)
    return pdf(*objects.toTypedArray())
}

private val pageTexts = listOf(
    "BT /F1 18 Tf 20 160 Td (Introduction to the widget) Tj ET " +
        "BT /F1 10 Tf 20 130 Td (The widget turns the crank.) Tj ET 1 0 0 rg 0 0 100 100 re f",
    "BT /F1 18 Tf 20 160 Td (Second part about gears) Tj ET BT /F1 10 Tf 20 130 Td (Gears mesh well.) Tj ET",
    "BT /F1 18 Tf 20 160 Td (Appendix) Tj ET BT /F1 10 Tf 20 130 Td (One more Widget here.) Tj ET",
)

// Three pages of 300 x 200 with text, a red square on the first, an outline, labels i, ii, A-1 and XMP.
private fun samplePdf(): ByteArray {
    val xmp = latin1("<?xpacket begin=\"\"?><x:xmpmeta xmlns:x=\"adobe:ns:meta/\"></x:xmpmeta><?xpacket end=\"r\"?>")
    val objects = listOf(
        "<< /Type /Catalog /Pages 2 0 R /Outlines 9 0 R /PageLabels << /Nums [0 << /S /r >> 2 << /P (A-) /S /D >>] >> " +
            "/Metadata 14 0 R >>",
        "<< /Type /Pages /Kids [3 0 R 4 0 R 5 0 R] /Count 3 >>",
        "<< /Type /Page /Parent 2 0 R /MediaBox [0 0 300 200] /Contents 6 0 R /Resources << /Font << /F1 13 0 R >> >> >>",
        "<< /Type /Page /Parent 2 0 R /MediaBox [0 0 300 200] /Contents 7 0 R /Resources << /Font << /F1 13 0 R >> >> >>",
        "<< /Type /Page /Parent 2 0 R /MediaBox [0 0 300 200] /Contents 8 0 R /Resources << /Font << /F1 13 0 R >> >> >>",
        null, null, null,
        "<< /Type /Outlines /First 10 0 R /Last 12 0 R /Count 3 >>",
        "<< /Title (Introduction) /Parent 9 0 R /Next 12 0 R /First 11 0 R /Last 11 0 R /Count 1 /Dest [3 0 R /Fit] >>",
        "<< /Title (Website) /Parent 10 0 R /A << /S /URI /URI (https://example.com/) >> >>",
        "<< /Title (Second part) /Parent 9 0 R /Prev 10 0 R /Dest [4 0 R /Fit] >>",
        "<< /Type /Font /Subtype /Type1 /BaseFont /Helvetica /Encoding /WinAnsiEncoding >>",
        null,
        "<< /Title (Kotlin test) /Author (Leyenda) >>",
    ).mapIndexed { i, body ->
        when {
            body != null -> latin1(body)
            i == 13 -> stream("/Type /Metadata /Subtype /XML", xmp)
            else -> stream("", latin1(pageTexts[i - 5]))
        }
    }
    return buildPdf(objects, "/Info 15 0 R")
}

private val passwordPad = intArrayOf(
    0x28, 0xBF, 0x4E, 0x5E, 0x4E, 0x75, 0x8A, 0x41, 0x64, 0x00, 0x4E, 0x56, 0xFF, 0xFA, 0x01, 0x08,
    0x2E, 0x2E, 0x00, 0xB6, 0xD0, 0x68, 0x3E, 0x80, 0x2F, 0x0C, 0xA9, 0xFE, 0x64, 0x53, 0x69, 0x7A,
).map { it.toByte() }.toByteArray()

private fun padded(password: String) = (latin1(password) + passwordPad).copyOf(32)

private fun md5(vararg parts: ByteArray): ByteArray {
    val d = MessageDigest.getInstance("MD5")
    for (p in parts) d.update(p)
    return d.digest()
}

private fun rc4(key: ByteArray, data: ByteArray): ByteArray {
    val s = IntArray(256) { it }
    var j = 0
    for (i in 0 until 256) {
        j = (j + s[i] + (key[i % key.size].toInt() and 0xFF)) and 0xFF
        s[i] = s[j].also { s[j] = s[i] }
    }
    var a = 0
    var b = 0
    return ByteArray(data.size) { k ->
        a = (a + 1) and 0xFF
        b = (b + s[a]) and 0xFF
        s[a] = s[b].also { s[b] = s[a] }
        (data[k].toInt() xor s[(s[a] + s[b]) and 0xFF]).toByte()
    }
}

// One page encrypted with the standard security handler (RC4, 40-bit key), user password "secret".
private fun encryptedPdf(): ByteArray {
    val id = md5(latin1("kotlin test"))
    val permissions = -44
    val o = rc4(md5(padded("owner")).copyOf(5), padded("secret"))
    val p = byteArrayOf(permissions.toByte(), (permissions shr 8).toByte(), (permissions shr 16).toByte(),
        (permissions shr 24).toByte())
    val key = md5(padded("secret"), o, p, id).copyOf(5)
    val u = rc4(key, passwordPad)
    val content = latin1("BT /F1 12 Tf 20 100 Td (Confidential widget) Tj ET")
    val objectKey = md5(key, byteArrayOf(4, 0, 0, 0, 0)).copyOf(10)
    val objects = listOf(
        latin1("<< /Type /Catalog /Pages 2 0 R >>"),
        latin1("<< /Type /Pages /Kids [3 0 R] /Count 1 >>"),
        latin1("<< /Type /Page /Parent 2 0 R /MediaBox [0 0 300 200] /Contents 4 0 R " +
            "/Resources << /Font << /F1 5 0 R >> >> >>"),
        stream("", rc4(objectKey, content)),
        latin1("<< /Type /Font /Subtype /Type1 /BaseFont /Helvetica >>"),
        latin1("<< /Filter /Standard /V 1 /R 2 /Length 40 /O <${hex(o)}> /U <${hex(u)}> /P $permissions >>"),
    )
    return buildPdf(objects, "/Encrypt 6 0 R /ID [<${hex(id)}> <${hex(id)}>]")
}

// ---- tests -------------------------------------------------------------------------------------------------

private fun testVersion() {
    val v = LeyendaPdf.version
    val parts = LeyendaPdf.versionString.split('.').map { it.toInt() }
    check(parts.size == 3 && v == (parts[0] shl 16) or (parts[1] shl 8) or parts[2], "version ${LeyendaPdf.versionString}")
    val tools = LeyendaPdf.toolsJson()
    for (name in listOf("document_info", "outline", "page_text", "search", "page_layout", "region_image", "chunks"))
        check(tools.contains("\"$name\""), "tools json lists $name")
}

private fun testDocument(ctx: Context, path: String, bytes: ByteArray) {
    ctx.open(path).use { doc ->
        ctx.open(bytes).use { fromBytes ->
            check(doc.fingerprint == fromBytes.fingerprint, "same fingerprint from file and bytes")
        }
        val info = doc.info
        check(info.pageCount == 3 && !info.encrypted && !info.repaired && info.permissions == -1, "info $info")
        check(info.pdfVersion == 1.7, "pdf version ${info.pdfVersion}")
        doc.completePages()
        check(doc.info.pagesComplete && doc.pageCount == 3, "complete pages")
        check(doc.metadata("Title") == "Kotlin test" && doc.metadata("Author") == "Leyenda", "metadata")
        check(doc.metadata("Keywords") == null, "absent metadata is null")
        check(doc.xmp?.contains("xmpmeta") == true, "xmp")
        check(Regex("[0-9a-f]{64}").matches(doc.fingerprint), "fingerprint ${doc.fingerprint}")
        check(doc.pageLabel(0) == "i" && doc.pageLabel(1) == "ii" && doc.pageLabel(2) == "A-1", "page labels")
        check(doc.pageIndex("ii") == 1 && doc.pageIndex("A-1") == 2 && doc.pageIndex("zz") == null, "page from label")
        check(doc.pageBox(0) == PageBox(0.0, 0.0, 300.0, 200.0, 0), "page box ${doc.pageBox(0)}")
        expectStatus(Status.ARGUMENT, "page box out of range") { doc.pageBox(3) }
        expectStatus(Status.ARGUMENT, "negative page box") { doc.pageBox(-1) }

        val outline = doc.outline()
        check(outline.size == 3, "outline size ${outline.size}")
        if (outline.size == 3) {
            check(outline[0].title == "Introduction" && outline[0].depth == 0 && outline[0].parent == -1 &&
                outline[0].page == 0 && outline[0].childCount == 1 && outline[0].next == 2, "outline item 0 ${outline[0]}")
            check(outline[1].title == "Website" && outline[1].depth == 1 && outline[1].parent == 0 &&
                outline[1].page == null && outline[1].uri == "https://example.com/", "outline item 1 ${outline[1]}")
            check(outline[2].title == "Second part" && outline[2].page == 1 && outline[2].uri == null,
                "outline item 2 ${outline[2]}")
            check(outline[0].action.kind == ActionKind.GOTO && outline[0].action.fit == Fit.PAGE &&
                outline[1].action.kind == ActionKind.URI && outline[0].color == Rgb(0f, 0f, 0f),
                "outline actions ${outline.map { it.action }}")
        }
    }
}

private fun testSearchAndChunks(doc: Document) {
    val hits = doc.search("widget")
    check(hits.size == 3, "search hits ${hits.size}")
    check(hits.map { it.page } == listOf(0, 0, 2), "search pages ${hits.map { it.page }}")
    for (h in hits) {
        check(h.snippet.substring(h.matchOffset, h.matchOffset + h.matchLength).equals("widget", ignoreCase = true),
            "snippet match $h")
    }
    check(doc.search("widget", SearchOptions(matchCase = true)).size == 2, "match case")
    check(doc.search("widget", firstPage = 1).map { it.page } == listOf(2), "search from page 1")
    check(doc.search("widget", lastPage = 1).size == 2, "search to page 1")
    check(doc.search("widget", limit = 1).size == 1, "search limit")
    check(doc.search("nothing like this").isEmpty(), "no match")
    var seen = 0
    doc.searchEach("widget") { ++seen; false }
    check(seen == 1, "searchEach stops")
    expectThrows<IllegalStateException>("exception from a callback") {
        doc.searchEach("widget") { throw IllegalStateException("stop") }
    }

    val blocks = doc.chunks()
    check(blocks.any { it.text.contains("turns the crank") && it.firstPage == 0 }, "block chunks")
    check(blocks.all { it.kind != null }, "block chunks have kinds")
    check(blocks.any { it.kind == BlockKind.HEADING && it.level > 0 }, "heading chunk")
    val sections = doc.chunks(ChunkOptions(mode = ChunkMode.SECTIONS, markdown = true))
    check(sections.isNotEmpty() && sections.all { it.kind == null }, "section chunks")
    check(sections.joinToString(" ") { it.text }.contains("Gears mesh"), "section text")
    val short = doc.chunks(ChunkOptions(maxChars = 10))
    check(short.any { it.continued }, "chunks cut at maxChars")
    check(doc.chunks(firstPage = 1, lastPage = 1).all { it.firstPage == 1 && it.lastPage == 1 }, "chunk page range")
    var chunkCount = 0
    doc.chunksEach { ++chunkCount; false }
    check(chunkCount == 1, "chunksEach stops")
}

private fun testTools(doc: Document) {
    val info = doc.callTool("document_info")
    check(!info.isError && info.text.contains("Kotlin test") && info.image == null && info.imageMime == null,
        "document_info: ${info.text}")
    val text = doc.callTool("page_text", "{\"page\":2}")
    check(!text.isError && text.text.contains("Gears mesh"), "page_text")
    val bad = doc.callTool("page_text", "{\"page\":9}")
    check(bad.isError, "page out of range is a tool error")
    val image = doc.callTool("region_image", "{\"page\":1,\"bbox\":[0,0,100,100],\"width\":64}")
    val png = image.image
    check(!image.isError && image.imageMime == "image/png", "region_image: ${image.text}")
    check(png != null && png.size > 8 && png[0] == 0x89.toByte() && png[1] == 'P'.code.toByte() &&
        png[2] == 'N'.code.toByte() && png[3] == 'G'.code.toByte(), "region_image PNG signature")
    expectStatus(Status.ARGUMENT, "unknown tool") { doc.callTool("no_such_tool") }
    expectStatus(Status.ARGUMENT, "arguments that are not an object") { doc.callTool("outline", "[1,2]") }
}

private fun testPage(doc: Document) {
    doc.loadPage(0).use { page ->
        check(page.index == 0 && page.box == PageBox(0.0, 0.0, 300.0, 200.0, 0), "page box")
        check(page.dropped == 0, "nothing dropped")
        val bmp = page.render(300)
        check(bmp.width == 300 && bmp.height == 200 && bmp.stride == 1200 && bmp.pixels.size == 240000, "bitmap size")
        val argb = bmp.argb()
        check(argb[190 * 300 + 10] == 0xFFFF0000.toInt(), "red square at the bottom left")
        check(argb[10 * 300 + 290] == 0xFFFFFFFF.toInt(), "white background at the top right")
        val at = (190 * 300 + 10) * 4
        check(bmp.pixels[at] == 0xFF.toByte() && bmp.pixels[at + 1] == 0.toByte() && bmp.pixels[at + 3] == 0xFF.toByte(),
            "RGBA byte order")
        val bgra = page.render(300, options = RenderOptions(format = PixelFormat.BGRA))
        check(bgra.pixels[at] == 0.toByte() && bgra.pixels[at + 2] == 0xFF.toByte() && bgra.argb()[190 * 300 + 10] == 0xFFFF0000.toInt(),
            "BGRA byte order")
        val zoomed = page.render(150, zoom = 2.0)
        check(zoomed.width == 150 && zoomed.height == 100, "zoomed size")

        val region = page.renderRegion(0.0, 0.0, 100.0, 100.0, 50)
        check(region.width == 50 && region.height == 50 && region.argb().all { it == 0xFFFF0000.toInt() }, "region render")
        expectStatus(Status.ARGUMENT, "empty region") { page.renderRegion(10.0, 10.0, 10.0, 10.0, 50) }
        val r = page.box.regionMatrix(0.0, 100.0, 300.0, 200.0, 300)
        check(r.height == 100 && r.matrix.size == 6, "region matrix")
        val box = page.box
        check(box.fitHeight(600) == 400 && box.fitMatrix(600)[0] == 2.0, "fit matrix")

        val h = box.fitHeight(64)
        val buffer = ByteBuffer.allocateDirect(64 * 4 * h)
        page.renderInto(buffer, 64, h, box.fitMatrix(64), stride = 64 * 4)
        check(buffer.get(0) == 0xFF.toByte() && buffer.get(((h - 2) * 64 + 2) * 4) == 0xFF.toByte() &&
            buffer.get(((h - 2) * 64 + 2) * 4 + 1) == 0.toByte(), "render into a buffer")
        val padded = ByteBuffer.allocateDirect(80 * 4 * h)
        page.renderInto(padded, 64, h, box.fitMatrix(64), stride = 80 * 4,
            options = RenderOptions(background = 0xFF0000FF.toInt()))
        check(padded.get(2) == 0xFF.toByte() && padded.get(0) == 0.toByte() && padded.get(64 * 4) == 0.toByte(),
            "stride and background")
        expectStatus(Status.ARGUMENT, "buffer too small") {
            page.renderInto(ByteBuffer.allocateDirect(100), 64, h, box.fitMatrix(64))
        }
        expectThrows<IllegalArgumentException>("heap buffer") {
            page.renderInto(ByteBuffer.allocate(64 * 4 * h), 64, h, box.fitMatrix(64))
        }
        expectThrows<IllegalArgumentException>("bad bitmap size") { page.render(DoubleArray(6), 0, 10) }
    }
    expectStatus(Status.ARGUMENT, "page index out of range") { doc.loadPage(3) }
    expectStatus(Status.ARGUMENT, "negative page index") { doc.loadPage(-1) }
    doc.loadPage(1, annotations = AnnotationFilter.NONE, text = false).use { page ->
        expectStatus(Status.UNSUPPORTED, "text of a page loaded without text") { page.text() }
    }
}

private fun testText(doc: Document) {
    val text: Text
    doc.loadPage(0).use { page -> text = page.text() }
    text.use {
        val n = text.count
        val all = text.string()
        check(n > 0 && all.contains("Introduction to the widget") && all.contains("turns the crank"), "text: $all")
        check(text.string(0, 12) == "Introduction", "text range '${text.string(0, 12)}'")
        check(text.plain().contains("Introduction to the widget The widget"), "plain: ${text.plain()}")
        check(text.markdown().contains("Introduction to the widget"), "markdown")
        check(text.markdown(Text.MARKDOWN_HEADERS_FOOTERS).isNotEmpty(), "markdown with flags")
        check(text.json().contains("\"blocks\"") && text.json().contains("turns the crank"), "json")
        val m = text.find("widget")
        check(m != null && text.string(m.index, m.count) == "widget", "find")
        check(text.find("WIDGET", SearchOptions(matchCase = true)) == null, "find with case")
        check(text.find("crank", start = n) == null, "find after the end")
        check(text.findAll("widget").count() == 2, "find all")
        if (m != null) {
            val s = text.snippet(m.index, m.count, 10)
            check(s.text.substring(s.matchOffset, s.matchOffset + s.matchLength) == "widget", "snippet $s")
        }
    }
    expectThrows<IllegalStateException>("closed text") { text.count }
}

// ---- links, destinations, annotations, attachments ----------------------------------------------------------

private fun navPdf(): ByteArray = pdf(
    "<< /Type /Catalog /Pages 2 0 R /Outlines 9 0 R /Dests 14 0 R /Names << /Dests 15 0 R >> >>",
    "<< /Type /Pages /Kids [3 0 R 5 0 R 7 0 R] /Count 3 >>",
    "<< /Type /Page /Parent 2 0 R /MediaBox [0 0 600 800] /Contents 4 0 R /Annots [16 0 R 17 0 R 18 0 R 19 0 R 20 0 R] >>",
    stream("", ""),
    "<< /Type /Page /Parent 2 0 R /MediaBox [0 0 600 800] /Contents 6 0 R >>",
    stream("", ""),
    "<< /Type /Page /Parent 2 0 R /MediaBox [0 0 600 800] /Contents 8 0 R >>",
    stream("", ""),
    "<< /Type /Outlines /First 10 0 R /Last 11 0 R /Count 2 >>", // 9
    "<< /Title (Chapter 1) /Parent 9 0 R /Dest [5 0 R /XYZ 10 700 0] /Next 11 0 R /F 2 /C [1 0 0] >>",
    "<< /Title (Named) /Parent 9 0 R /Prev 10 0 R /A << /S /Named /N /NextPage >> >>", // 11
    "<< /intro [7 0 R /Fit] >>", // 12 (unused)
    "<< /Limits [(a) (m)] /Names [(alpha) [3 0 R /FitH 500] (beta) [5 0 R /FitR 1 2 3 4]] >>", // 13
    "<< /intro [7 0 R /Fit] >>", // 14
    "<< /Kids [13 0 R 21 0 R] >>", // 15
    "<< /Type /Annot /Subtype /Link /Rect [100 100 50 50] /Dest /intro >>", // 16
    "<< /Type /Annot /Subtype /Link /Rect [0 0 10 10] /A << /S /GoToR /F (other.pdf) /D [4 /Fit] /NewWindow true >> >>",
    "<< /Type /Annot /Subtype /Link /Rect [200 200 300 220] /QuadPoints [200 220 300 220 200 200 300 200] " +
        "/A << /S /URI /URI (http://x.y) >> >>", // 18
    "<< /Type /Annot /Subtype /Link /Rect [0 0 1 1] /Dest (beta) >>", // 19
    "<< /Type /Annot /Subtype /Text /Rect [0 0 5 5] >>", // 20
    "<< /Limits [(n) (z)] /Names [(sec2) << /D [5 0 R /XYZ null 400 2] >>] >>", // 21
)

private fun testLinks(ctx: Context) {
    ctx.open(navPdf()).use { doc ->
        val outline = doc.outline()
        check(outline.size == 2 && outline[0].action.kind == ActionKind.GOTO && outline[0].action.fit == Fit.XYZ &&
            outline[0].action.left == 10.0 && outline[0].action.top == 700.0 && outline[0].page == 1 &&
            outline[0].bold && !outline[0].italic && outline[0].color == Rgb(1f, 0f, 0f), "outline action ${outline.firstOrNull()}")
        check(outline.getOrNull(1)?.action?.let { it.kind == ActionKind.NAMED && it.name == "NextPage" && it.page == null } == true,
            "named action ${outline.getOrNull(1)}")

        val links = doc.loadPage(0).use { it.links() } // the list outlives the page
        check(links.size == 4, "links ${links.size}")
        if (links.size == 4) {
            val l0 = links[0]
            check(l0.x0 == 50.0 && l0.y0 == 50.0 && l0.x1 == 100.0 && l0.y1 == 100.0 && l0.quads.isEmpty(), "link 0 $l0")
            check(l0.action.kind == ActionKind.GOTO && l0.action.page == 2 && l0.action.fit == Fit.PAGE, "link 0 action")
            val a1 = links[1].action
            check(a1.kind == ActionKind.REMOTE && a1.file == "other.pdf" && a1.page == 4 && a1.fit == Fit.PAGE && a1.newWindow,
                "link 1 $a1")
            check(links[2].quads == listOf(Quad(200.0, 200.0, 300.0, 200.0, 300.0, 220.0, 200.0, 220.0)),
                "link 2 quads ${links[2].quads}")
            check(links[2].action.kind == ActionKind.URI && links[2].action.uri == "http://x.y" && links[2].action.file == null,
                "link 2 action")
            val a3 = links[3].action
            check(a3.kind == ActionKind.GOTO && a3.page == 1 && a3.fit == Fit.RECT && a3.left == 1.0 && a3.bottom == 2.0 &&
                a3.right == 3.0 && a3.top == 4.0, "link 3 $a3")
            check(links.hit(250.0, 210.0) === links[2] && links.hit(75.0, 75.0) === links[0], "link hit")
            check(links.hit(0.5, 0.5) === links[3] && links.hit(500.0, 500.0) == null, "topmost link hit, no link")
            check(links.hit(Double.NaN, 0.5) == null, "link hit at NaN")
        }

        val alpha = doc.findDest("alpha")
        check(alpha != null && alpha.kind == ActionKind.GOTO && alpha.page == 0 && alpha.fit == Fit.H && alpha.top == 500.0,
            "dest alpha $alpha")
        check(doc.findDest("intro")?.let { it.page == 2 && it.fit == Fit.PAGE } == true, "dest intro")
        check(doc.findDest("sec2")?.let { it.page == 1 && it.left.isNaN() && it.top == 400.0 } == true,
            "dest sec2 ${doc.findDest("sec2")}")
        check(doc.findDest("nope") == null && doc.findDest("") == null, "missing dest")
        expectThrows<IllegalArgumentException>("NUL in a destination name") { doc.findDest("a\u0000") }
    }
}

private fun annotationsPdf(): ByteArray = pdf(
    "<< /Type /Catalog /Pages 2 0 R /Names << /EmbeddedFiles << /Names [(a.txt) 13 0 R] >> >> >>",
    "<< /Type /Pages /Kids [3 0 R] /Count 1 >>",
    "<< /Type /Page /Parent 2 0 R /MediaBox [0 0 600 800] /Annots [4 0 R 5 0 R 6 0 R 7 0 R 8 0 R 9 0 R 10 0 R 11 0 R] >>",
    "<< /Type /Annot /Subtype /Text /Rect [10 10 30 30] /Contents (Please fix) /T (Ann) /NM (c1) " +
        "/M (D:20240131120000Z) /Popup 7 0 R /C [1 0 0] >>", // 4: 0
    "<< /Type /Annot /Subtype /Text /Rect [10 10 30 30] /Contents (Done) /T (Bob) /IRT 4 0 R >>", // 5: 1
    "<< /Type /Annot /Subtype /Text /Rect [10 10 30 30] /T (Bob) /IRT 4 0 R /State (Accepted) " +
        "/StateModel (Review) /F 32 >>", // 6: 2
    "<< /Type /Annot /Subtype /Popup /Rect [40 40 200 120] /Parent 4 0 R >>", // 7: 3
    "<< /Type /Annot /Subtype /Highlight /Rect [100 100 50 90] /QuadPoints [50 100 100 100 50 90 100 90] " +
        "/C [1 1 0] /CA 0.5 /Contents (key) >>", // 8: 4
    "<< /Type /Annot /Subtype /FileAttachment /Rect [0 0 10 10] /FS << /Type /Filespec /F (notes.txt) " +
        "/EF << /F 12 0 R >> >> >>", // 9: 5
    "<< /Type /Annot /Subtype /Text /Rect [0 0 1 1] /IRT 11 0 R >>", // 10: 6
    "<< /Type /Annot /Subtype /Text /Rect [0 0 1 1] /IRT 10 0 R >>", // 11: 7
    stream("/Type /EmbeddedFile /Subtype /text#2Fplain /Params << /Size 5 >>", "hello"), // 12
    "<< /Type /Filespec /F (a.txt) /UF <FEFF0061002E007400780074> /Desc (An attachment) /EF << /F 14 0 R >> >>",
    stream("/Type /EmbeddedFile /Filter /FlateDecode", zlib(latin1("abc"))), // 14
)

// One annotation per 10 x 10 slot (subtype, flags), each drawing a black square through its appearance.
private val annotSlots = listOf(
    "Square" to 0, "Square" to 2, "Square" to 4, "Square" to 6, "Square" to 32, "Square" to 34, "Square" to 36,
    "Square" to 38, "Widget" to 0, "Widget" to 4, "Widget" to 36, "Widget" to 6, "Popup" to 4, "Popup" to 0,
)

private fun annotSlotsPdf(): ByteArray {
    val n = annotSlots.size
    val objects = arrayListOf<Any>(
        "<< /Type /Catalog /Pages 2 0 R >>",
        "<< /Type /Pages /Kids [3 0 R] /Count 1 >>",
        "<< /Type /Page /Parent 2 0 R /MediaBox [0 0 ${n * 10} 10] /Annots [${(0 until n).joinToString(" ") { "${5 + it} 0 R" }}] >>",
        stream("/Type /XObject /Subtype /Form /BBox [0 0 10 10]", "0 g 0 0 10 10 re f"),
    )
    annotSlots.forEachIndexed { i, (subtype, flags) ->
        objects += "<< /Type /Annot /Subtype /$subtype /Rect [${i * 10} 0 ${i * 10 + 10} 10] /F $flags /AP << /N 4 0 R >> >>"
    }
    return pdf(*objects.toTypedArray())
}

// A row of 10 x 10 slots: 'k' where slot i is drawn black, 'w' where it is blank.
private fun slotRow(page: Page, slots: Int, layers: Layers? = null): String {
    val w = slots * 10
    val bmp = page.render(doubleArrayOf(1.0, 0.0, 0.0, -1.0, 0.0, 10.0), w, 10, RenderOptions(format = PixelFormat.RGBA, layers = layers))
    return (0 until slots).map { if ((bmp.pixels[(5 * w + it * 10 + 5) * 4].toInt() and 0xFF) < 128) 'k' else 'w' }
        .joinToString("")
}

private fun expectedSlots(intent: RenderIntent, filter: AnnotationFilter): String = annotSlots.map { (subtype, f) ->
    var drawn = if (intent == RenderIntent.VIEW) (f and (2 or 32)) == 0 else (f and (2 or 4)) == 4
    if (subtype == "Popup" || filter == AnnotationFilter.NONE) drawn = false
    if (filter == AnnotationFilter.FORMS && subtype != "Widget") drawn = false
    if (drawn) 'k' else 'w'
}.joinToString("")

private fun testAnnotations(ctx: Context) {
    ctx.open(annotationsPdf()).use { doc ->
        val page = doc.loadPage(0)
        val a = page.annotations()
        check(a.size == 8, "annotations ${a.size}")
        if (a.size == 8) {
            check(a[0].type == "Text" && a[0].contents == "Please fix" && a[0].author == "Ann" && a[0].name == "c1" &&
                a[0].modified == "D:20240131120000Z" && a[0].state == "" && a[0].created == "", "annotation 0 ${a[0]}")
            check(a[0].inReplyTo == null && a[0].popup == 3 && a[0].color == Rgb(1f, 0f, 0f) && !a[0].hasFile,
                "annotation 0 links")
            check(a[1].inReplyTo == 0 && a[1].contents == "Done" && !a[1].replyIsGroup && a[1].color == null, "reply ${a[1]}")
            check(a[2].inReplyTo == 0 && a[2].state == "Accepted" && a[2].stateModel == "Review" &&
                a[2].flags == Annotation.NO_VIEW, "review state ${a[2]}")
            check(a[3].type == "Popup" && a[3].parent == 0 && a[3].x1 == 200.0, "popup ${a[3]}")
            check(a[4].type == "Highlight" && a[4].quads.size == 1 && a[4].opacity == 0.5f && a[4].y0 == 90.0 &&
                a[4].y1 == 100.0, "highlight ${a[4]}")
            check(a[4].quads.firstOrNull()?.let { it.x0 == 50.0 && it.y0 == 90.0 && it.x2 == 100.0 && it.y2 == 100.0 } == true,
                "highlight quad")
            check(a[5].hasFile && a[5].fileName == "notes.txt" && a[5].fileSize == 5L, "file attachment ${a[5]}")
            check(page.annotationFile(5)?.let { String(it, Charsets.UTF_8) } == "hello", "annotation file")
            check(page.annotationFile(0) == null && page.annotationFile(99) == null, "annotation without a file")
            check(a.subList(6, 8).count { it.inReplyTo == null } == 1, "reply cycle cut")
        }
        page.close()

        val at = doc.attachments()
        check(at.size == 1 && at[0].name == "a.txt" && at[0].description == "An attachment" && at[0].fileSize == -1L &&
            at[0].mime == "", "attachments $at")
        check(doc.attachmentData(0)?.contentEquals(latin1("abc")) == true, "attachment data")
        check(doc.attachmentData(1) == null && doc.attachmentData(-1) == null, "attachment out of range")
    }
    ctx.open(samplePdf()).use { doc ->
        check(doc.attachments().isEmpty(), "no attachments")
        doc.loadPage(0).use { check(it.annotations().isEmpty() && it.links().isEmpty(), "no annotations") }
    }

    // Annotations drawn by intent and filter; the list is not filtered.
    ctx.open(annotSlotsPdf()).use { doc ->
        val n = annotSlots.size
        doc.loadPage(0).use { page ->
            check(slotRow(page, n) == "kwkwwwwwkkwwww", "annotations drawn by default: ${slotRow(page, n)}")
            val list = page.annotations()
            check(list.size == n && list[2].flags == Annotation.PRINT, "annotation list not filtered")
        }
        for (intent in RenderIntent.entries) for (filter in AnnotationFilter.entries) {
            doc.loadPage(0, annotations = filter, intent = intent).use { page ->
                val row = slotRow(page, n)
                check(row == expectedSlots(intent, filter), "annotations for $intent $filter: $row")
            }
        }
        check(expectedSlots(RenderIntent.PRINT, AnnotationFilter.ALL) == "wwkwwwkwwkkwww", "print expectation")
    }
}

// ---- layers ----------------------------------------------------------------------------------------------

// Four squares: A (red) in layer A, B (blue) in layer B, green in A nested in B, black when both are off.
// Layer B starts off; A and B form a radio-button group; "None" turns everything off.
private fun layersPdf(): ByteArray = pdf(
    "<< /Type /Catalog /Pages 2 0 R /OCProperties << /OCGs [5 0 R 6 0 R] /D << /OFF [6 0 R] " +
        "/Order [[(Group) 5 0 R] 6 0 R] /RBGroups [[5 0 R 6 0 R]] /Locked [6 0 R] >> " +
        "/Configs [<< /Name (None) /BaseState /OFF >>] >> >>",
    "<< /Type /Pages /Kids [3 0 R] /Count 1 >>",
    "<< /Type /Page /Parent 2 0 R /MediaBox [0 0 60 80] /Contents 4 0 R /Resources << " +
        "/Properties << /a 5 0 R /b 6 0 R /m 7 0 R >> /Font << $HELV >> >> >>",
    stream("", "/OC /a BDC 1 0 0 rg 0 60 20 20 re f BT /F1 4 Tf 2 2 Td (Shown) Tj ET EMC " +
        "/OC /b BDC 0 0 1 rg 30 60 20 20 re f BT /F1 4 Tf 30 2 Td (Hidden) Tj ET " +
        "/OC /a BDC 0 1 0 rg 0 20 20 20 re f EMC EMC " +
        "/OC /m BDC 0 g 30 20 20 20 re f EMC"),
    "<< /Type /OCG /Name (Layer A) >>",
    "<< /Type /OCG /Name (Layer B) >>",
    "<< /Type /OCMD /OCGs [5 0 R 6 0 R] /P /AllOff >>",
)

// The colours of the four squares: 'r', 'g', 'b', 'k' or 'w'.
private fun squares(page: Page, layers: Layers?): String {
    val bmp = page.render(doubleArrayOf(1.0, 0.0, 0.0, -1.0, 0.0, 80.0), 60, 80,
        RenderOptions(format = PixelFormat.RGBA, layers = layers))
    fun at(x: Int, y: Int): Char {
        val o = ((80 - y) * 60 + x) * 4
        val r = bmp.pixels[o].toInt() and 0xFF
        val g = bmp.pixels[o + 1].toInt() and 0xFF
        val b = bmp.pixels[o + 2].toInt() and 0xFF
        return when {
            r > 200 && g > 200 && b > 200 -> 'w'
            r > 200 -> 'r'
            g > 200 -> 'g'
            b > 200 -> 'b'
            else -> 'k'
        }
    }
    return "${at(10, 70)}${at(40, 70)}${at(10, 30)}${at(40, 30)}"
}

// Five layers, one black square each: A (View OFF, Print ON), B (Print OFF), C (off by default, Export ON),
// D (no usage), L (locked, Print OFF). The default configuration's /AS applies each event's category to all of
// them; configuration "Alt" turns everything on and B off for printing.
private fun usagePdf(): ByteArray {
    val all = "[5 0 R 6 0 R 7 0 R 8 0 R 9 0 R]"
    val auto = "/AS [<< /Event /View /OCGs $all /Category [/View] >> << /Event /Print /OCGs $all /Category [/Print] >> " +
        "<< /Event /Export /OCGs $all /Category [/Export] >>]"
    val content = listOf("A", "B", "C", "D", "L").mapIndexed { i, n -> "/OC /$n BDC 0 g ${i * 10} 0 10 10 re f EMC\n" }
        .joinToString("")
    return pdf(
        "<< /Type /Catalog /Pages 2 0 R /OCProperties << /OCGs $all /D << /OFF [7 0 R] /Locked [9 0 R] $auto >> " +
            "/Configs [<< /Name (Alt) /BaseState /ON /AS [<< /Event /Print /OCGs [6 0 R] /Category [/Print] >>] >>] >> >>",
        "<< /Type /Pages /Kids [3 0 R] /Count 1 >>",
        "<< /Type /Page /Parent 2 0 R /MediaBox [0 0 50 10] /Contents 4 0 R /Resources << " +
            "/Properties << /A 5 0 R /B 6 0 R /C 7 0 R /D 8 0 R /L 9 0 R >> >> >>",
        stream("", content),
        "<< /Type /OCG /Name (A) /Usage << /View << /ViewState /OFF >> /Print << /PrintState /ON >> >> >>",
        "<< /Type /OCG /Name (B) /Usage << /Print << /PrintState /OFF >> >> >>",
        "<< /Type /OCG /Name (C) /Usage << /Export << /ExportState /ON >> >> >>",
        "<< /Type /OCG /Name (D) >>",
        "<< /Type /OCG /Name (L) /Usage << /Print << /PrintState /OFF >> >> >>",
    )
}

private fun testLayers(ctx: Context) {
    ctx.open(layersPdf()).use { doc ->
        val page = doc.loadPage(0)
        doc.layers().use { layers ->
            val list = layers.layers
            check(list.size == 2 && list[0].name == "Layer A" && list[0].visible && !list[0].locked &&
                list[1].name == "Layer B" && !list[1].visible && list[1].locked, "layers $list")
            val rows = layers.rows
            check(rows.size == 3 && rows[0].layer == null && rows[0].label == "Group" && rows[0].depth == 0 &&
                rows[1].layer == 0 && rows[1].label == null && rows[1].depth == 1 && rows[2].layer == 1 && rows[2].depth == 0,
                "layer rows $rows")
            check(layers.configs == listOf("None"), "layer configs ${layers.configs}")
            check(squares(page, null) == "rwww" && squares(page, layers) == "rwww", "default layers")
            layers.setVisible(1, true) // B on turns A off
            check(squares(page, layers) == "wbww", "radio group: ${squares(page, layers)}")
            check(squares(page, null) == "rwww", "renders without the layers object keep the default")
            layers.setVisible(0, true)
            check(!layers.layers[1].visible, "A on turns B off")
            layers.applyConfig(0)
            check(squares(page, layers) == "wwwk", "configuration None: ${squares(page, layers)}")
            layers.applyConfig(null)
            check(squares(page, layers) == "rwww", "default configuration")
            expectStatus(Status.ARGUMENT, "configuration out of range") { layers.applyConfig(1) }
            expectStatus(Status.ARGUMENT, "layer out of range") { layers.setVisible(2, true) }
            page.text().use { check(it.string() == "Shown", "text of hidden layers left out: '${it.string()}'") }

            // Changing the layers while other threads render with them.
            val errors = AtomicInteger()
            val workers = (0 until 4).map {
                thread {
                    try {
                        repeat(20) { if (squares(page, layers) !in setOf("rwww", "wbww")) errors.incrementAndGet() }
                    } catch (e: Throwable) {
                        System.err.println("layers thread: $e")
                        errors.incrementAndGet()
                    }
                }
            }
            repeat(40) { layers.setVisible(it % 2, true) }
            workers.forEach { it.join() }
            check(errors.get() == 0, "renders while layers change: ${errors.get()} errors")
        }
        val closed = doc.layers()
        closed.close()
        expectThrows<IllegalStateException>("render with closed layers") { squares(page, closed) }
        page.close()
    }

    // Initial visibility by intent, and layers set to the states of another intent.
    ctx.open(usagePdf()).use { doc ->
        val shown = RenderIntent.entries.associateWith { i -> doc.loadPage(0, intent = i).use { slotRow(it, 5) } }
        check(shown == mapOf(RenderIntent.VIEW to "wkwkk", RenderIntent.PRINT to "kwwkw", RenderIntent.EXPORT to "kkkkk"),
            "layers by intent $shown")
        doc.layers().use { layers ->
            check(layers.layers.joinToString("") { if (it.visible) "1" else "0" } == "01011", "view state")
            doc.loadPage(0).use { page ->
                layers.applyIntent(RenderIntent.PRINT)
                check(slotRow(page, 5, layers) == "kwwkw", "print state on a view page")
                check(layers.layers[4].let { it.locked && !it.visible }, "automatic state of a locked layer")
                layers.applyIntent(RenderIntent.EXPORT)
                check(slotRow(page, 5, layers) == "kkkkk", "export state")
                layers.applyIntent(RenderIntent.PRINT)
                layers.applyConfig(0)
                check(slotRow(page, 5, layers) == "kwkkk", "alternate configuration for print")
            }
        }
    }
}

// ---- looks ------------------------------------------------------------------------------------------------

// A page of 30 x 10: a black square, a red square, then white.
private fun looksPdf(): ByteArray = pdf(
    "<< /Type /Catalog /Pages 2 0 R >>",
    "<< /Type /Pages /Kids [3 0 R] /Count 1 >>",
    "<< /Type /Page /Parent 2 0 R /MediaBox [0 0 30 10] /Contents 4 0 R >>",
    stream("", "0 g 0 0 10 10 re f 1 0 0 rg 10 0 10 10 re f"),
)

// The 0xRRGGBB colours of the page rendered 30 x 10 with [options].
private fun looksRow(page: Page, options: RenderOptions): IntArray =
    page.render(doubleArrayOf(1.0, 0.0, 0.0, -1.0, 0.0, 10.0), 30, 10, options.copy(format = PixelFormat.RGBA))
        .argb().map { it and 0xFFFFFF }.toIntArray()

private fun testLooks(ctx: Context) {
    ctx.open(looksPdf()).use { doc ->
        doc.loadPage(0).use { page ->
            val plain = looksRow(page, RenderOptions())
            check(plain[5 * 30 + 5] == 0x000000 && plain[5 * 30 + 15] == 0xFF0000 && plain[5 * 30 + 25] == 0xFFFFFF,
                "plain look")
            val night = looksRow(page, RenderOptions(looks = setOf(Look.NIGHT)))
            check(night[5 * 30 + 5] == 0xFFFFFF && night[5 * 30 + 15] == 0xFF0000 && night[5 * 30 + 25] == 0x000000,
                "night look: %06x %06x %06x".format(night[5 * 30 + 5], night[5 * 30 + 15], night[5 * 30 + 25]))
            val sepia = looksRow(page, RenderOptions(paper = 0xF0E0C0))
            check(sepia[5 * 30 + 5] == 0x000000 && sepia[5 * 30 + 25] == 0xF0E0C0, "paper tint")
            val two = looksRow(page, RenderOptions(levels = 2))
            check(two.all { it == 0x000000 || it == 0xFFFFFF } && 0x000000 in two && 0xFFFFFF in two,
                "two levels of grey")
            val diffusion = looksRow(page, RenderOptions(levels = 2, dither = Dither.DIFFUSION, ditherX = 3, ditherY = 1))
            check(diffusion.all { it == 0x000000 || it == 0xFFFFFF }, "two levels with diffusion")
            val panel = looksRow(page, RenderOptions(looks = setOf(Look.COLOR_PANEL), levels = 4, contrast = 50,
                textDarken = 50))
            check(panel.all { c -> (0..2).all { (c shr (8 * it) and 0xFF) in setOf(0, 85, 170, 255) } },
                "colour panel levels")
            expectStatus(Status.ARGUMENT, "one level") { looksRow(page, RenderOptions(levels = 1)) }
            expectStatus(Status.ARGUMENT, "contrast out of range") { looksRow(page, RenderOptions(contrast = 101)) }
            expectStatus(Status.ARGUMENT, "text darken out of range") { looksRow(page, RenderOptions(textDarken = -1)) }
            val buffer = ByteBuffer.allocateDirect(30 * 10 * 4)
            expectStatus(Status.ARGUMENT, "levels out of range into a buffer") {
                page.renderInto(buffer, 30, 10, doubleArrayOf(1.0, 0.0, 0.0, -1.0, 0.0, 10.0),
                    options = RenderOptions(levels = 257))
            }
        }
    }
}

// Cyan, then magenta overprinted in mode 1: blue on press.
private fun overprintPdf(): ByteArray = pdf(
    "<< /Type /Catalog /Pages 2 0 R >>",
    "<< /Type /Pages /Kids [3 0 R] /Count 1 >>",
    "<< /Type /Page /Parent 2 0 R /MediaBox [0 0 30 10] /Contents 4 0 R " +
        "/Resources << /ExtGState << /O << /OP true /op true /OPM 1 >> >> >> >>",
    stream("", "1 0 0 0 k 0 0 30 10 re f /O gs 0 1 0 0 k 0 0 30 10 re f"),
)

private fun testOverprint(ctx: Context) {
    ctx.open(overprintPdf()).use { doc ->
        doc.loadPage(0).use { page ->
            val auto = looksRow(page, RenderOptions())[5 * 30 + 15]
            val on = looksRow(page, RenderOptions(overprint = Overprint.ON))[5 * 30 + 15]
            val off = looksRow(page, RenderOptions(overprint = Overprint.OFF))[5 * 30 + 15]
            check(auto == off && (off shr 16) > 200, "not PDF/X: drawn as without simulation (%06x)".format(off))
            check((on shr 16) < 100 && (on and 0xFF) > 100, "simulated: cyan and magenta make blue (%06x)".format(on))
        }
    }
}

// Lines thinner than a pixel: opaque, by coverage, or balanced (opaque when alone).
private fun testThinLines() {
    val pdf = pages(listOf("0 g 0.05 w 10 10.5 m 500 10.5 l S"), "")
    Context().use { ctx -> ctx.open(pdf).use { doc ->
        doc.loadPage(0).use { page ->
            val m = doubleArrayOf(1.0, 0.0, 0.0, -1.0, 0.0, 20.0)
            fun red(t: ThinLines) = (page.render(m, 300, 20, RenderOptions(thinLines = t, format = PixelFormat.RGBA)).argb()[9 * 300 + 200] shr 16) and 0xFF
            check(red(ThinLines.OPAQUE) < 64, "thin line opaque")
            check(red(ThinLines.COVERAGE) > 200, "thin line by coverage")
            check(red(ThinLines.BALANCED) < 64, "lone thin line opaque when balanced")
        }
    } }
}

// Glyphs are drawn from font programs: the build's substitute fonts (next to the test's directory).
private fun testGlyphs(dir: File) {
    val fonts = File(dir.absoluteFile.parentFile?.parentFile, "substitute-fonts")
    if (!fonts.isDirectory) return
    val pdf = pages(listOf("0 g BT /F1 31 Tf 40.3 700.2 Td (Quarter pixels again and again) Tj ET"), "/Font << $HELV >>")
    Context(fontDir = fonts.path).use { ctx -> ctx.open(pdf).use { doc ->
        doc.loadPage(0).use { page ->
            val m = doubleArrayOf(0.5, 0.0, 0.0, -0.5, 0.0, 400.0)
            fun draw(g: Glyphs) = page.render(m, 300, 400, RenderOptions(glyphs = g, format = PixelFormat.RGBA)).argb()
            val exact = draw(Glyphs.EXACT)
            val fast = draw(Glyphs.FAST)
            check(exact.count { (it and 0xFF) < 128 } > 300, "text drawn")
            check(!exact.contentEquals(fast), "fast glyphs lie on quarter pixels")
            check(draw(Glyphs.FAST).contentEquals(fast), "fast glyphs again, from the cache")
            check(draw(Glyphs.EXACT).contentEquals(exact), "exact glyphs again")
        }
    } }
}

// ---- organising pages ---------------------------------------------------------------------------------------

private fun testPages(ctx: Context) {
    // Pages told apart by width: 100, 110, 120, 130; labelled 1 to 4.
    val pdf = pdf(
        "<< /Type /Catalog /Pages 2 0 R /PageLabels << /Nums [0 << /S /D >>] >> >>",
        "<< /Type /Pages /Kids [3 0 R 4 0 R 5 0 R 6 0 R] /Count 4 >>",
        "<< /Type /Page /Parent 2 0 R /MediaBox [0 0 100 100] >>",
        "<< /Type /Page /Parent 2 0 R /MediaBox [0 0 110 100] >>",
        "<< /Type /Page /Parent 2 0 R /MediaBox [0 0 120 100] >>",
        "<< /Type /Page /Parent 2 0 R /MediaBox [0 0 130 100] >>",
    )
    fun widths(d: Document) = (0 until d.pageCount).map { (d.pageBox(it).x1 - d.pageBox(it).x0).toInt() }
    fun labels(d: Document) = (0 until d.pageCount).map { d.pageLabel(it) ?: "" }
    ctx.open(pdf).use { doc ->
        doc.movePages(listOf(3), 1)
        check(widths(doc) == listOf(100, 130, 110, 120), "moved: ${widths(doc)}")
        check(labels(doc) == listOf("1", "4", "2", "3"), "labels follow: ${labels(doc)}")
        doc.deletePages(listOf(0, 2))
        check(widths(doc) == listOf(130, 120), "deleted: ${widths(doc)}")
        doc.duplicatePages(listOf(1))
        check(widths(doc) == listOf(130, 120, 120), "duplicated: ${widths(doc)}")
        doc.rotatePages(listOf(0), 270)
        check(doc.pageBox(0).rotate == 270, "rotated")
        check(doc.undo() == 0 && doc.pageBox(0).rotate == 0, "rotation undone")
        expectStatus(Status.ARGUMENT, "rotation not by quarter turns") { doc.rotatePages(listOf(0), 45) }
        expectStatus(Status.ARGUMENT, "every page deleted") { doc.deletePages(listOf(0, 1, 2)) }
        val out = File.createTempFile("leyenda-extract", ".pdf")
        try {
            doc.extractPages(listOf(2, 0), out.path)
            check(widths(doc) == listOf(130, 120, 120), "the document stays")
            ctx.open(out.path).use { part ->
                check(widths(part) == listOf(120, 130), "extracted: ${widths(part)}")
                check(labels(part) == listOf("3", "4"), "extracted labels: ${labels(part)}")
            }
        } finally {
            out.delete()
        }
    }
    // Inserted: blank and ruled pages, pages of another document, a merge.
    ctx.open(pdf).use { doc ->
        doc.insertBlankPages(0, 2, 200.0, 300.0, PageTemplate.DOTTED, 10.0)
        doc.insertBlankPages(6)
        check(widths(doc) == listOf(200, 200, 100, 110, 120, 130, 595), "inserted: ${widths(doc)}")
        check(labels(doc) == listOf("1", "2", "1", "2", "3", "4", "5"), "labels: ${labels(doc)}")
        ctx.open(pdf).use { other ->
            doc.insertPages(other, 1, listOf(3, 3))
            doc.append(other)
        }
        check(widths(doc) == listOf(200, 130, 130, 200, 100, 110, 120, 130, 595, 100, 110, 120, 130), "merged: ${widths(doc)}")
        check(doc.undoCount == 4, "four steps")
        expectStatus(Status.ARGUMENT, "inserted out of range") { doc.insertBlankPages(99) }
        expectStatus(Status.ARGUMENT, "inserted from itself") { doc.insertPages(doc, 0) }
        doc.undo()
        doc.undo()
        check(widths(doc) == listOf(200, 200, 100, 110, 120, 130, 595), "undone: ${widths(doc)}")
        // Margins beyond a page.
        check(doc.pageMargins(2) == PageMargins.ZERO, "no margins")
        doc.setPageMargins(2, PageMargins(left = 20.0))
        check(widths(doc)[2] == 120 && doc.pageMargins(2) == PageMargins(left = 20.0), "margins: ${widths(doc)}")
        expectStatus(Status.ARGUMENT, "negative margin") { doc.setPageMargins(2, PageMargins(top = -1.0)) }
        doc.setPageMargins(2, PageMargins.ZERO)
        check(widths(doc)[2] == 100, "margins taken away")
        // Callouts, typewriter text, replaced text.
        val callout = Markup(
            MarkupKind.FREE_TEXT, x0 = 50.0, y0 = 60.0, x1 = 95.0, y1 = 90.0, text = "Look",
            points = floatArrayOf(10f, 10f), lineStart = LineEnding.OPEN_ARROW, intent = FreeTextIntent.CALLOUT,
            alignment = FreeTextAlignment.RIGHT,
        )
        val steps0 = doc.undoCount
        doc.addMarkup(0, callout)
        doc.addMarkup(0, callout.copy(intent = FreeTextIntent.TYPEWRITER, points = FloatArray(0)))
        expectStatus(Status.ARGUMENT, "callout without its tip") { doc.addMarkup(0, callout.copy(points = FloatArray(0))) }
        val rid = doc.addMarkup(
            0, Markup(MarkupKind.REPLACE, quads = listOf(Quad(10.0, 50.0, 60.0, 50.0, 60.0, 62.0, 10.0, 62.0)), text = "new"),
        )
        doc.deleteAnnotation(0, rid)
        check(doc.undoCount == steps0 + 4, "free text and replace steps: ${doc.undoCount}")
        // XFDF.
        val xfdf = doc.exportXfdf(fileName = "d.pdf")
        check(String(xfdf, Charsets.UTF_8).startsWith("<?xml"), "xfdf")
        val xr = doc.importXfdf(xfdf, fields = false)
        check(xr.annotationsAdded + xr.annotationsSkipped == 0 && xr.sameDocument != false, "xfdf back: $xr")
        expectStatus(Status.FORMAT, "XFDF with a document type") { doc.importXfdf("<!DOCTYPE x><xfdf/>".toByteArray()) }
        // Outline editing.
        val outline0 = doc.outline().size
        val oi = doc.addOutlineItem(OutlineItemEdit("Added", page = 1, top = 40.0))
        doc.addOutlineItem(OutlineItemEdit("Inner"), parent = oi)
        doc.setOutlineItem(oi, OutlineItemEdit(title = "Renamed", open = true, italic = true))
        check(doc.outline()[oi].title == "Renamed" && doc.outline()[oi + 1].title == "Inner", "outline: ${doc.outline()}")
        expectStatus(Status.ARGUMENT, "outline item under itself") { doc.moveOutlineItem(oi, parent = oi + 1) }
        doc.moveOutlineItem(oi + 1)
        doc.deleteOutlineItem(oi)
        check(doc.outline().size == outline0 + 1 && doc.outline().last().title == "Inner", "outline after: ${doc.outline()}")
        expectStatus(Status.ARGUMENT, "outline item without a title") { doc.addOutlineItem(OutlineItemEdit()) }
        // Tape, file attachments, notes in layers.
        val tid = doc.addMarkup(0, Markup(MarkupKind.TAPE, x0 = 10.0, y0 = 10.0, x1 = 60.0, y1 = 30.0))
        doc.setAnnotationHidden(0, tid, true)
        val fid = doc.addFileAttachment(
            0, 70.0, 95.0, "abc".toByteArray(), "a.txt", mimeType = "text/plain", icon = FileAttachmentIcon.TAG,
        )
        doc.setAnnotationLayer(0, tid, "Notes")
        doc.layers().use { l -> check(l.layers.map { it.name } == listOf("Notes"), "note layer: ${l.layers}") }
        doc.loadPage(0).use { page ->
            val list = page.annotations()
            val tape = list.first { it.name == tid }
            check(tape.markupKind == MarkupKind.TAPE && tape.layer == "Notes", "tape: $tape")
            check(tape.flags and Annotation.HIDDEN != 0, "tape lifted")
            val fi = list.indexOfFirst { it.name == fid }
            check(list[fi].type == "FileAttachment" && list[fi].fileName == "a.txt", "file: ${list[fi]}")
            check(page.annotationFile(fi)?.decodeToString() == "abc", "file contents")
            check(list[fi].markupKind == null, "file attachment kind")
        }
        doc.setAnnotationLayer(0, tid, null)
        expectStatus(Status.ARGUMENT, "hiding an unknown annotation") { doc.setAnnotationHidden(0, "lp-none", true) }
        expectStatus(Status.ARGUMENT, "file without a name") { doc.addFileAttachment(0, 1.0, 1.0, ByteArray(0), "") }
        // Stamps, images and stickers.
        check(Markup.standardStamps.size == 14 && Markup.standardStamps[0] == "Approved", "standard stamps")
        val approved = Markup.stamp("NotApproved", 0.0, 0.0, 90.0, 40.0)
        check(approved.text == "Not Approved" && approved.color.r > 0.5f, "standard stamp: $approved")
        check(Markup.stamp("Revisado").text == "Revisado", "custom stamp")
        val before = doc.undoCount
        val sid = doc.addMarkup(0, approved.copy(text = "Not Approved\nJ. Doe"))
        doc.setAnnotationRect(0, sid, 10.0, 10.0, 60.0, 30.0)
        val px = ByteArray(2 * 2 * 4) { if (it % 4 == 3 || it % 4 == 0) 0xFF.toByte() else 0 }
        val kid = doc.addImageStamp(0, 0.0, 0.0, 20.0, 20.0, StampImage.Rgba(px, 2, 2), contents = "Sticker")
        check(kid != sid && doc.undoCount == before + 3, "image stamp: ${doc.undoCount}")
        expectStatus(Status.ARGUMENT, "few pixels") {
            doc.addImageStamp(0, 0.0, 0.0, 20.0, 20.0, StampImage.Rgba(px, 2, 3))
        }
        expectStatus(Status.ARGUMENT, "not a JPEG") {
            doc.addImageStamp(0, 0.0, 0.0, 20.0, 20.0, StampImage.Jpeg(byteArrayOf(-1, -40, 0, 0)))
        }
    }
}

// ---- progress -----------------------------------------------------------------------------------------------

private fun progressPdf(content: String): ByteArray = pdf(
    "<< /Type /Catalog /Pages 2 0 R >>",
    "<< /Type /Pages /Kids [3 0 R] /Count 1 >>",
    "<< /Type /Page /Parent 2 0 R /MediaBox [0 0 100 100] /Contents 4 0 R >>",
    stream("", content),
)

private class Events : ProgressListener {
    val all = ArrayList<Triple<Stage, Long, Long>>()
    override fun onProgress(stage: Stage, done: Long, total: Long) {
        all += Triple(stage, done, total)
    }
    fun ok(stage: Stage, total: Long): Boolean = all.isNotEmpty() && all.all { it.first == stage && it.third == total } &&
        all.zipWithNext().all { (a, b) -> a.second <= b.second } && all.last().second == total
}

private fun testProgress(ctx: Context) {
    val content = buildString { repeat(20000) { append("0 0 1 1 re f\n") } }
    val bytes = progressPdf(content)
    val opening = Events()
    ctx.open(bytes, progress = opening).use { doc ->
        check(opening.all.isEmpty(), "an intact file from memory: nothing to report")
        val loading = Events()
        doc.loadPage(0, progress = loading).close()
        check(loading.ok(Stage.CONTENTS, content.length.toLong()), "page contents: ${loading.all}")
    }
    val reading = Events()
    ctx.open(BytesReader(bytes, bytes.size), progress = reading).close()
    check(reading.ok(Stage.READ, bytes.size.toLong()), "reader: ${reading.all}")
    // A file whose cross-reference cannot be found: rebuilt.
    val damaged = latin1(String(bytes, Charsets.ISO_8859_1).replace(Regex("startxref\\s+\\d+"), "startxref\n999999"))
    val repairing = Events()
    ctx.open(damaged, progress = repairing).close()
    check(repairing.ok(Stage.REPAIR, damaged.size.toLong()), "repair: ${repairing.all}")
    // What the listener throws comes out of the call.
    try {
        ctx.open(damaged, progress = { _, _, _ -> throw IllegalStateException("stop") }).close()
        check(false, "listener exception: none")
    } catch (e: IllegalStateException) {
        check(e.message == "stop", "listener exception: ${e.message}")
    }
    CancelToken().use { cancel ->
        cancel.fire()
        expectStatus(Status.CANCELLED, "open cancelled") { ctx.open(damaged, cancel = cancel).close() }
    }
}

// ---- forms and fonts -------------------------------------------------------------------------------------

private fun formPdf(): ByteArray {
    val ap = "/AP << /N << /Yes 20 0 R /Off 20 0 R >> >>"
    val objects = arrayListOf<Any>(
        "<< /Type /Catalog /Pages 2 0 R /AcroForm << /Fields [5 0 R 6 0 R 8 0 R 9 0 R 12 0 R 13 0 R] >> >>",
        "<< /Type /Pages /Kids [3 0 R 4 0 R] /Count 2 >>",
        "<< /Type /Page /Parent 2 0 R /MediaBox [0 0 600 800] /Annots [5 0 R 7 0 R] >>",
        "<< /Type /Page /Parent 2 0 R /MediaBox [0 0 600 800] /Annots [8 0 R 10 0 R 11 0 R 12 0 R 13 0 R] >>",
        "<< /FT /Tx /T (name) /TU (Your name) /V (Ann) /MaxLen 20 /Subtype /Widget /Rect [10 10 110 30] /P 3 0 R /Ff 2 >>",
        "<< /FT /Tx /T (addr) /Kids [7 0 R] >>", // 6
        "<< /T (city) /V <FEFF004D0061006400720069006400F1> /Parent 6 0 R /Subtype /Widget /Rect [10 40 110 60] >>",
        "<< /FT /Btn /T (agree) /V /Yes /AS /Yes /Subtype /Widget /Rect [0 0 10 10] $ap >>", // 8
        "<< /FT /Btn /T (color) /Ff 49152 /V /blue /Kids [10 0 R 11 0 R] >>", // 9
        "<< /Parent 9 0 R /Subtype /Widget /Rect [0 20 10 30] /AS /Off /AP << /N << /red 20 0 R /Off 20 0 R >> >> >>",
        "<< /Parent 9 0 R /Subtype /Widget /Rect [20 20 30 30] /AS /blue /AP << /N << /Off 20 0 R /blue 20 0 R >> >> >>",
        "<< /FT /Ch /T (list) /Ff 2097152 /Opt [[(r) (Red)] (Green)] /V [(r) (Green)] /DV (r) " +
            "/Subtype /Widget /Rect [0 40 50 80] >>", // 12
        "<< /FT /Sig /T (sig) /Subtype /Widget /Rect [0 0 0 0] >>", // 13
    )
    repeat(6) { objects += "null" }
    objects += stream("/Type /XObject /Subtype /Form /BBox [0 0 10 10]", "") // 20
    return pdf(*objects.toTypedArray())
}

private fun testForms(ctx: Context) {
    ctx.open(formPdf()).use { doc ->
        val f = doc.formFields()
        check(f.size == 6, "form fields ${f.size}")
        if (f.size == 6) {
            check(f[0].name == "name" && f[0].label == "Your name" && f[0].type == FieldType.TEXT && f[0].value == "Ann" &&
                f[0].maxLength == 20 && f[0].flags and FormField.REQUIRED != 0 && f[0].widgets.size == 1, "text field ${f[0]}")
            check(f[0].widgets[0].let { it.page == 0 && it.x0 == 10.0 && it.y1 == 30.0 }, "text field widget")
            check(f[1].name == "addr.city" && f[1].value == "Madridñ" && f[1].widgets.firstOrNull()?.page == 0 &&
                f[1].maxLength == null, "inherited field ${f[1]}")
            check(f[2].type == FieldType.CHECKBOX && f[2].value == "Yes" &&
                f[2].widgets.firstOrNull()?.let { it.page == 1 && it.onState == "Yes" && it.on } == true, "check box ${f[2]}")
            check(f[3].type == FieldType.RADIO && f[3].value == "blue" && f[3].widgets.size == 2 &&
                f[3].widgets[0].onState == "red" && !f[3].widgets[0].on && f[3].widgets[1].onState == "blue" &&
                f[3].widgets[1].on, "radio group ${f[3]}")
            check(f[4].type == FieldType.LIST && f[4].flags and FormField.MULTISELECT != 0 &&
                f[4].values == listOf("r", "Green") && f[4].defaultValue == "r", "list ${f[4]}")
            check(f[4].options.map { it.exportValue to it.display } == listOf("r" to "Red", "Green" to "Green"),
                "list options ${f[4].options}")
            check(f[5].type == FieldType.SIGNATURE && !f[5].isSigned && f[5].value == "" && f[5].values.isEmpty(),
                "signature ${f[5]}")
        }
        val info = doc.formInfo
        check(info.xfa == Xfa.NONE && info.fieldCount == 6 && !info.hasCalculations && !info.hasDocumentScripts,
            "form info $info")
    }

    // Hybrid XFA with a calculated field.
    val hybrid = pdf(
        "<< /Type /Catalog /Pages 2 0 R /AcroForm << /Fields [4 0 R 5 0 R] /XFA [(template) 6 0 R] >> >>",
        "<< /Type /Pages /Kids [3 0 R] /Count 1 >>",
        "<< /Type /Page /Parent 2 0 R /MediaBox [0 0 100 100] /Annots [4 0 R 5 0 R] >>",
        "<< /FT /Tx /T (a) /Subtype /Widget /Rect [0 0 10 10] /V (1) >>",
        "<< /FT /Tx /T (sum) /Subtype /Widget /Rect [0 20 10 30] /AA << /C << /S /JavaScript /JS (x) >> >> >>",
        "<< >>",
    )
    ctx.open(hybrid).use { doc ->
        val info = doc.formInfo
        check(info.xfa == Xfa.HYBRID && !info.needsRendering && info.hasCalculations && !info.hasScripts &&
            info.fieldCount == 2 && !info.hasDocumentScripts, "hybrid form info $info")
        val f = doc.formFields()
        check(f.size == 2 && !f[0].hasCalculation && f[1].hasCalculation && !f[1].hasScripts, "calculated field")
    }

    // Document scripts without a form.
    val scripted = pdf(
        "<< /Type /Catalog /Pages 2 0 R /OpenAction 4 0 R >>",
        "<< /Type /Pages /Kids [3 0 R] /Count 1 >>",
        "<< /Type /Page /Parent 2 0 R /MediaBox [0 0 200 200] >>",
        "<< /S /JavaScript /JS (app.alert\\(1\\);) >>",
    )
    ctx.open(scripted).use { doc ->
        val info = doc.formInfo
        check(info.hasDocumentScripts && info.xfa == Xfa.NONE && info.fieldCount == 0, "document scripts $info")
        check(doc.formFields().isEmpty(), "no form fields")
    }
}

// Without installed fonts: the substitutes' names are the same on every machine.
private fun testFonts() = Context(systemFonts = false).use { ctx ->
    val fontsPdf = pdf(
        "<< /Type /Catalog /Pages 2 0 R >>",
        "<< /Type /Pages /Kids [3 0 R] /Count 1 >>",
        "<< /Type /Page /Parent 2 0 R /Resources 12 0 R >>",
        "<< /Type /Font /Subtype /TrueType /BaseFont /ABCDEF+Arial /FontDescriptor 9 0 R >>",
        "<< /Type /Font /Subtype /Type1 /BaseFont /Courier-Bold /Encoding /WinAnsiEncoding >>",
        "<< /Type /Font /Subtype /Type3 /Encoding << /Differences [0 /a] >> /Resources << >> >>",
        "<< /Type /Font /Subtype /Type0 /BaseFont /Gothic /Encoding /Identity-H /DescendantFonts [8 0 R] >>",
        "<< /Type /Font /Subtype /CIDFontType0 /BaseFont /Gothic >>",
        "<< /Type /FontDescriptor /FontFile2 3 0 R /FontFile3 1 0 R >>",
        "<< /Type /XObject /Subtype /Form /Resources << /Font << /Z 11 0 R >> >> >>",
        "<< /Type /Font /Subtype /Type1 /BaseFont /Times-Roman >>",
        "<< /Font << /A 4 0 R /B 5 0 R /C 6 0 R /D 7 0 R /A2 4 0 R /Bad 99 >> /XObject << /X 10 0 R >> >>",
    )
    ctx.open(fontsPdf).use { doc ->
        CancelToken().use { cancel ->
            cancel.fire()
            expectStatus(Status.CANCELLED, "cancelled fonts") { doc.fonts(cancel) }
        }
        val f = doc.fonts()
        check(f.size == 5, "fonts ${f.size}")
        if (f.size == 5) {
            check(f[0].name == "Arial" && f[0].subset && !f[0].embedded && f[0].type == FontType.TRUETYPE &&
                f[0].substitute == "texgyreheros-regular" && !f[0].substituteAvailable && f[0].page == 0, "font 0 ${f[0]}")
            check(f[1].name == "Courier-Bold" && f[1].substitute == "LiberationMono-Bold" &&
                f[1].encoding == "WinAnsiEncoding", "font 1 ${f[1]}")
            check(f[2].type == FontType.TYPE3 && f[2].embedded && f[2].substitute == "" && f[2].encoding == "custom" &&
                f[2].name == "", "font 2 ${f[2]}")
            check(f[3].type == FontType.CID_TYPE0 && f[3].composite && f[3].encoding == "Identity-H", "font 3 ${f[3]}")
            check(f[4].name == "Times-Roman", "font 4 ${f[4]}")
        }
    }
}

// An ASiC-S container: a text file and a detached CAdES signature over it by the test signer below.
private val asicsContainer = java.util.Base64.getDecoder().decode("UEsDBBQAAAAAAAAAIQCoQ1mqHwAAAB8AAAAIAAAAbWltZXR5cGVhcHBsaWNhdGlvbi92bmQuZXRzaS5hc2ljLXMremlwUEsDBBQAAAAAAAAAIQBWGjOdGgAAABoAAAALAAAAY29udGVudC50eHRMZXllbmRhUERGIHNpZ25lZCBjb250ZW50ClBLAwQUAAAACAAAACEAzlw6piQHAAD8CQAAFgAAAE1FVEEtSU5GL3NpZ25hdHVyZS5wN3O1VnlYU1cWz1uykRAIkeVDMYEIEqJwX8KusmMAUbSIIIIYgQKWzRBKwZHlyTKgUlSm0KgQRbRp0QLj9LNaKlMWQazoqBVqURCporZVHBYVxnkPREK//jedv975nXvOvef87jnnPoAzJ2hMm0K/wnFdiA6rceYwwJlDMARhuoBFY24r9INiERSGSDBrBqlx+gGAIx4Ah63VCAzBhD3QfWcAsagU4IGxAJOGhKA0HuwbjBkCHgl02OzA2MzY5Bi5YGNsmhIzBSakGmFztdWC91JSlGCxsa7EEZNInAFwkAKHcGNdKQkd3sI/4QQcstAOG6JSEBzSoxB6HRiHIMrXktL19YGI6NmTa1Xtmi4oadhuNFA37FDfEeXqCLsjrMuDwyG89VZZpbZDR5duEcexBuj8M3VCv+2ipMfCnLDDhz0X7m6va9gfPLrspMM5197sfKcLRf8ShQ4GBq53C+t1dzM31EQcsv9iXfpVh4v5Fj2hvw6n0l7EhI+XZdRf2R6cYBbz/Mpd96aeSbdTlkOpLuX1P9xBOpyPx3dJL/3mU6ns4ds2DrYWHP8kI1SPo5FJOwNMm/g/BqwLCf1Z0NaU1LnG4Frg1D8MX78o2bCwy9vJVEK1F//c4BR+K2hnBdr5ZFtMp2jkI/NPKpBu8ZruTV4hFWsfJ5wbHtaRNWSt/n709sXDMAJRoBpf4A0MCA7NeBD0BmUAGvEhL5xD6vRIHUrUAA2YkZiDGqEL9P+SkNDRvUqlI61uXrHnq5y7Uzbjv6sPhOS3sf3z2Ke7cuCzuWejHF169Aet1JNVnJJc6d0P0ySBdaID45cSfM+zgu6PRKVda5IqNkgWVqIxgVGJK1v2WeHgl9fn4eyHnqVHy839ln1wrjV5anlF3EnBaGR/xAqv9LPhSS6P/+5WIraq+lB85oosUjxyzJ2/aUHVg6KNhrY7Dt5asynC+mrBDWbt6dpnqmV59k1OItFl+qKd+2zkDh87i1X4nfqJiJG6I41dWZl1YXiZQ6nj0obinzbKTDWPQnqy2o5pOMO8imeerKJGWeRhIaNz1CM03XWkvN9wa+VvL1s/dbXzChhu8+h4xemzjti/oFeRl2D52rY3/EIAfeUvU73ZkWcAjvoTfYTN9BCTcqyx5ebQGN3k/9xLEnuilyQuwEUifQtBxvwTTIARCag8PX8fb9/g5ZhEau/g6OQcjrGBDrliw0Y8k+WYMTAkEcrmyOSK6JbTcsH6Fo0iNgtbCixnYlk8f0FAeAmWC97tBzYTudCJXK+uIkqIMS0gEB3xoqBBdCNFUyXHopYmCS49cDtQie29Lh/6VpIndzt5LCD0ugxohPVWsIVUcyh8S+QXz61rqh+qQrsjdP4tsXhee15Vg0M9RCffnM7LjIfCgDK/ZGnN0zyaWaJkUgwxDaJS6QiqVcf+ZSmPb//0YgX3+i7sn+6xjK8vMNYBPrksRAmKcv+40FNJAy6aAOLy9OXJco/Yj+RJqYmxtkriNnC2NjohBiLMAOjPcM2cY5kHuDP06ZB8kRQmyNUmNCYRIwrVvQ+hahZ7zhzIZ6OHIDQEBIMlsxhAhSbxSmWqq51dSnRaqq324UD8zgou5L+1ipbPs7FTEMVjG61QAoxMio/aAGtgpV6itigUzHooEv/QJRGYky4ClChL4groKGXvUw8IJt+R6SwK9/Mh4PQucAQluAAMGg2llK4mhsushBJ3NCPRZnYhpd8/NtPDhM34Mr/1zufHH31D1ekKaGpJL1AVr0UCGA7eA49CG5xvJkXKqiazZEXdTqYGtUJpKL9tbG1/yUSKyu29zdKBqBZ74+wtN6x2N0+qLPKkud7VltypR9Uvt91vXlM8nOL5/pKtou0eK8cSuPde5WYZuLImchePf2f3w6br9/5m5B1R+FUvpbxgYZ+Tf1p72Ldu/f0ZF612nJ3EW+KLjOO+8Yde9ja15tf954iwZ2PwZseB7JXJ0q2XJqpuVZaURXAucXdYdtCcuWKu8L6ir2FCZeYsiD+akzZ2o4X65oTeqa2MgdMv/AMSS5M63qh8stlFy3bHGAWNDp1QGE+2u29f/T2en9Mvw3B4OfEgi8jRvPZ/Hxna40j7R0CNQzsJr1n6mQim/WcAFs2tUDE97akjlYYDu7lVFLNABa8si1X+EpdT9jWfPWvTVAcwcuMHfdN6zX+9HHUOuVD8HGTOOehhiWCHViiQjTYw0gYw2c8zfgidaPpZGYZhSi5RO3MY8gB0GlXMQWD6fL01yCuhsWbP1oftsF0gE2SAdFTger5FdXDJx0/GP61cVZWZteLoYp6s7+I+rl75X/N8PKsB2AB8Tnj9uTeg83Y2EmMLlQFf2JzywMd0YA9/LNjUZxHecPyDvT+2f5ctutcpjD50cNRpMGgPLPAblO/RPCipHprc8LS5asHBictlBXJsVcXDh0VxRpa8mv8CUEsBAhQDFAAAAAAAAAAhAKhDWaofAAAAHwAAAAgAAAAAAAAAAAAAAIABAAAAAG1pbWV0eXBlUEsBAhQDFAAAAAAAAAAhAFYaM50aAAAAGgAAAAsAAAAAAAAAAAAAAIABRQAAAGNvbnRlbnQudHh0UEsBAhQDFAAAAAgAAAAhAM5cOqYkBwAA/AkAABYAAAAAAAAAAAAAAIABiAAAAE1FVEEtSU5GL3NpZ25hdHVyZS5wN3NQSwUGAAAAAAMAAwCzAAAA4AcAAAAA")

private fun testContainers(ctx: Context) {
    val c = ctx.openContainer(asicsContainer, "content.asics")
    check(c.kind == ContainerKind.SIMPLE && c.mimeType == "application/vnd.etsi.asic-s+zip", "container kind")
    check(c.problems == "" && c.mainObject == 0 && c.manifests.isEmpty(), "container problems ${c.problems}")
    check(c.objects.size == 1 && c.objects[0].name == "content.txt" && c.objects[0].mimeType == "text/plain", "objects")
    check(c.objects[0].data.contentEquals("LeyendaPDF signed content\n".toByteArray()), "object data")
    check(c.objects[0].signatureCount == 1 && c.signatures.size == 1, "signature count")
    val s = c.signatures[0]
    check(s.name == "META-INF/signature.p7s" && s.format == ContainerSignatureFormat.CADES && s.manifest == null, "name")
    check(s.counterSignatureOf == null, "not a counter-signature")
    check(s.covers == listOf(0) && s.certificates[0].contentEquals(signerCertificate), "covers and certificate")
    check(s.digest == CheckResult.PASSED && s.value == CheckResult.PASSED, "checks ${s.problems}")
    check(s.signingCertificate == CheckResult.PASSED && s.references == CheckResult.NOT_DONE, "certificate check")
    check(s.level == ContainerSignatureLevel.BASELINE_B && s.timestampTime == null && s.digestAlgorithm == "SHA-256",
        "level")
    check(s.signer.isNotEmpty() && s.signingTime != null && s.problems == "", "signer")
    expectStatus(Status.FORMAT, "not a container") { ctx.openContainer("PK".toByteArray()) }
}

private fun testContainerSigning(ctx: Context) {
    val created = ctx.createContainer(
        ContainerKind.EXTENDED,
        listOf("document.pdf" to "%PDF-1.7\n".toByteArray(), "notes/read me.txt" to "n".toByteArray()),
        1798761600,
    )
    check(created.kind == ContainerKind.EXTENDED && created.signatures.isEmpty(), "created container")
    check(created.objects.map { it.name } == listOf("document.pdf", "notes/read me.txt"), "created objects")
    expectStatus(Status.ARGUMENT, "two files in ASiC-S") {
        ctx.createContainer(ContainerKind.SIMPLE, listOf("a.txt" to ByteArray(1), "b.txt" to ByteArray(1)))
    }
    val options = ContainerSigningOptions(
        signerCertificate, SignatureKeyType.ECDSA, listOf(rootCertificate), time = 1798765200,
        commitment = CommitmentType.PROOF_OF_APPROVAL, country = "ES", locality = "Sevilla",
    )
    val stored = ctx.prepareContainerSignature(created, options).use { s ->
        check(s.digest?.size == 32 && s.digestInfo == null && s.signature == null, "session data")
        check(String(s.manifest!!).contains("URI=\"notes/read%20me.txt\""), "manifest")
        s.stored
    }
    val signed = ContainerSigningSession.load(stored).use { s ->
        s.setSignature(ByteArray(64) { 0x42 }, rawEcdsa = true)
        check(s.timestampRequest != null, "time-stamp request")
        expectStatus(Status.FORMAT, "not a reply") { s.setTimestamp("x".toByteArray()) }
        s.write(ctx, created)
    }
    check(signed.signatures.size == 1, "signed")
    val g = signed.signatures[0]
    check(g.name == "META-INF/signature001.p7s" && g.digest == CheckResult.PASSED, "signature ${g.problems}")
    check(g.references == CheckResult.PASSED && g.level == ContainerSignatureLevel.BASELINE_B, "signature level")
    check(g.covers == listOf(0, 1) && signed.manifests[0].references[0].rootfile, "covers")
    ctx.containerValidationData(signed).use { v ->
        check(v.certificates.size == 2 && v.needs.isNotEmpty(), "validation needs")
        expectStatus(Status.ARGUMENT, "nothing to add") { ctx.applyValidationData(signed, v, 0) }
    }
    ctx.prepareContainerTimestamp(signed).use { s ->
        check(s.signedAttributes == null && s.timestampRequest != null, "archive session")
        check(String(s.manifest!!).contains("META-INF/signature001.p7s"), "archive manifest")
        expectStatus(Status.ARGUMENT, "no token") { s.write(ctx, signed) }
    }
    expectStatus(Status.ARGUMENT, "nothing signed") { ctx.prepareContainerTimestamp(created).close() }
}

private fun testSignatures(ctx: Context) {
    // An unsigned signature field and usage rights whose byte range does not fit the file.
    val signed = pdf(
        "<< /Type /Catalog /Pages 2 0 R /AcroForm << /Fields [4 0 R] >> /Perms << /UR3 5 0 R >> >>",
        "<< /Type /Pages /Kids [3 0 R] /Count 1 >>",
        "<< /Type /Page /Parent 2 0 R /MediaBox [0 0 200 200] /Annots [4 0 R] >>",
        "<< /FT /Sig /T (Author) /Subtype /Widget /Rect [0 0 0 0] /P 3 0 R >>",
        "<< /Type /Sig /Filter /Adobe.PPKLite /SubFilter /adbe.pkcs7.detached /Name (Rights) " +
            "/ByteRange [0 1 2 3] /Contents <00> >>",
    )
    ctx.open(signed).use { doc ->
        val report = doc.signatures()
        check(report.revisionCount == 1, "signature revisions ${report.revisionCount}")
        val s = report.signatures
        check(s.size == 2, "signatures ${s.size}")
        val field = s.firstOrNull { it.source == SignatureSource.FIELD }
        check(field != null && field.kind == SignatureKind.APPROVAL && field.fieldName == "Author" && !field.isSigned &&
            field.revision == null && field.mdpLevel == 0 && field.changes == 0 &&
            field.verdict == SignatureVerdict.UNCHANGED && field.widgets.size == 1 &&
            field.widgets[0].page == 0 && !field.widgets[0].visible, "unsigned field $field")
        val rights = s.firstOrNull { it.source == SignatureSource.PERMS }
        check(rights != null && rights.kind == SignatureKind.USAGE_RIGHTS && rights.signer == "Rights" &&
            rights.fieldName == "" && rights.filter == "Adobe.PPKLite" && rights.subFilter == "adbe.pkcs7.detached" &&
            !rights.byteRangeOk && !rights.coversRevision && rights.revision == null && rights.widgets.isEmpty(),
            "usage rights $rights")
        check(Signature.CHANGED_FORM == 1 && Signature.CHANGED_OTHER == 32, "change bits")
    }
    ctx.open(samplePdf()).use { doc ->
        val report = doc.signatures()
        check(report.signatures.isEmpty() && report.revisionCount == 1, "no signatures $report")
    }
}

// A test signer (ECDSA P-256) and its root, whose keys are not in this repository.
private val signerCertificate = java.util.Base64.getDecoder().decode("MIIESTCCAzGgAwIBAgIJAKGyw9Tl9gcYMA0GCSqGSIb3DQEBCwUAMEAxCzAJBgNVBAYTAkVTMRUwEwYDVQQKDAxMZXllbmRhIFRlc3QxGjAYBgNVBAMMEUxleWVuZGEgVGVzdCBSb290MB4XDTI2MTIyODAwNTMyNFoXDTI5MDkyMzAwNTMyNFowdzELMAkGA1UEBhMCRVMxGDAWBgNVBAUTD0lEQ0VTLTEyMzQ1Njc4WjEMMAoGA1UEKgwDQW5hMRcwFQYDVQQEDA5HYXJjw61hIFDDqXJlejEnMCUGA1UEAwweR2FyY8OtYSBQw6lyZXogQW5hIC0gMTIzNDU2NzhaMFkwEwYHKoZIzj0CAQYIKoZIzj0DAQcDQgAETwcWcr2YDiKlBjJTjpHXTHQxi9Fh5b4ygWE+pqFKV9FHMKkjsCYCIjOpk1pbXavxKKOf55pXz1wK9DIi8aW6mqOCAdgwggHUMAkGA1UdEwQCMAAwDgYDVR0PAQH/BAQDAgbAMBMGA1UdJQQMMAoGCCsGAQUFBwMEMB0GA1UdDgQWBBRJkG/q19zzOxHRezHBP2UIubsITjAfBgNVHSMEGDAWgBQQfGlpyM89mgozn8A7g7Z/3v0q9zBwBgNVHREEaTBngRBhbmFAZXhhbXBsZS50ZXN0ggxleGFtcGxlLnRlc3SkKzApMRIwEAYDVQQFEwkxMjM0NTY3OFoxEzARBgNVBAMMCkFuYSBHYXJjaWGgGAYJKwYBBAGsZgEEoAsMCTEyMzQ1Njc4WjBhBggrBgEFBQcBAQRVMFMwJAYIKwYBBQUHMAGGGGh0dHA6Ly9vY3NwLmV4YW1wbGUudGVzdDArBggrBgEFBQcwAoYfaHR0cDovL2NhLmV4YW1wbGUudGVzdC9yb290LmNydDAxBgNVHR8EKjAoMCagJKAihiBodHRwOi8vY3JsLmV4YW1wbGUudGVzdC9yb290LmNybDAhBgNVHSAEGjAYMAkGBwQAi+xAAQIwCwYJKwYBBAGGjR8BMDcGCCsGAQUFBwEDBCswKTAIBgYEAI5GAQEwCAYGBACORgEEMBMGBgQAjkYBBjAJBgcEAI5GAQYBMA0GCSqGSIb3DQEBCwUAA4IBAQAMCK+ExNuqoui8BQrLSr3DdYWaiU0DSgg1Q+HoV7E41G1dR578ekeHzzcaEqUjM1cfxfZN4Ir4b5o+Ulkz4V/DNBd+W9MmfcD8miKBM4BDnyUR/eif+WDiwEuJ6W9BZiReKWJAPPZpEd/6gHoSOgv4gB73wi/WVtHflRZDXIa22QCUhRvdN0lzxli+PuDgd78marT8gsNohxdnvEkB+dm9xISs/pwj2FRTWTbhfjxuM17H+J7VmIqQXA7HEWolyAY4ESsRI+Jy3bH4mh04IGidf3P208MF/6QPp14I4a3zSUpsjm3I/5pEfgyHLH1kFk/15aRyF/zGP2JGzYKEf+BH")
private val rootCertificate = java.util.Base64.getDecoder().decode("MIIDQDCCAiigAwIBAgIBATANBgkqhkiG9w0BAQsFADBAMQswCQYDVQQGEwJFUzEVMBMGA1UECgwMTGV5ZW5kYSBUZXN0MRowGAYDVQQDDBFMZXllbmRhIFRlc3QgUm9vdDAeFw0yNjEyMjgwMDUzMDVaFw0zNjEyMjUwMDUzMDVaMEAxCzAJBgNVBAYTAkVTMRUwEwYDVQQKDAxMZXllbmRhIFRlc3QxGjAYBgNVBAMMEUxleWVuZGEgVGVzdCBSb290MIIBIjANBgkqhkiG9w0BAQEFAAOCAQ8AMIIBCgKCAQEAuTKOULBMAynw69CexqnLAW3pL/VMDViT3Zx0RlwvnAvK4+lVE1Ameo4u5Z0nWytnC+EHH66sI0hiKW3qI39Ym5tBG33GrLGNU/UspjW4Otl+hDe7h9IpV+NMTFA+WNk/PiEVqVyTNKtOdc41v4Qi2Ffu6XAG82Ra95B3sMxiU2kdZPHM3j+92Pw+pyXlcDmUsNbbA8g4omjLM8fvRJh02B8usuPEhaKWd1cPDqlHM8lKGr0f2kpOVVfmIMW9bclLEtBM/bUV+/OKURvLQzcaMgU0K+axN1rVT3GXBMnrYGTJKfJ4IZaXA88rS89WQlWXTeppuOnpCkexekbN9de/mwIDAQABo0UwQzASBgNVHRMBAf8ECDAGAQH/AgEBMA4GA1UdDwEB/wQEAwIBBjAdBgNVHQ4EFgQUEHxpacjPPZoKM5/AO4O2f979KvcwDQYJKoZIhvcNAQELBQADggEBALLGqmXse38CtIC0XzY52BDjJqD8ng6KgDPednMyTKwpkffHaUW6C0/i8l9z0L0zclEyG5gEZExfbDzDjCaCMO37ugJ+50GOnZQhSCxruMRu/S2XZ6Yg9V3gXDtCdbRabTnqsz6KKyaediuuzEddK/KhPx9WFJ7kh1QVLmqS1UtWXCjOhdMJpa2l8JosgTS9NykpygcccYwqYTWPOCuagtuw+FzyrJyyy3p5rFiCkDWONiexidxURxqp6FXYesWhqQ7pE5fwQQuHskddmyMIyfVAV3U68pTgFV6Y7/nEmTovQkrpxUDI+g7dKFyNFNlygWkl+y7ZWrtKBzzt/dl+Xa4=")

private fun testSigning(ctx: Context, dir: File) {
    val file = File(dir, "kotlin-signing.pdf")
    file.writeBytes(samplePdf())
    ctx.open(file.path).use { doc ->
        expectStatus(Status.FORMAT, "signing with no certificate") {
            doc.prepareSignature(SigningOptions(byteArrayOf(1, 2), SignatureKeyType.RSA)).close()
        }
        val options = SigningOptions(
            signerCertificate, SignatureKeyType.ECDSA, listOf(rootCertificate), rect = floatArrayOf(10f, 10f, 90f, 40f),
            reason = "Aprobado", time = 1798761600, policy = SignaturePolicy.AGE_1_9,
        )
        val stored = doc.prepareSignature(options).use { s ->
            check(s.signedAttributes.isNotEmpty() && s.signedAttributes[0] == 0x31.toByte(), "signed attributes")
            check(s.digest.size == 32 && s.digestInfo == null && s.signature == null, "session data")
            s.stored
        }
        SigningSession.load(stored).use { s ->
            expectStatus(Status.ARGUMENT, "raw ECDSA of an odd length") { s.setSignature(ByteArray(63), rawEcdsa = true) }
            s.setSignature(ByteArray(64) { 0x21 }, rawEcdsa = true)
            check((s.signature?.size ?: 0) > 1000, "CMS signature")
            s.write(doc, file.path)
        }
        val sig = doc.signatures().signatures
        check(sig.size == 1 && sig[0].fieldName == "Signature1" && sig[0].subFilter == "ETSI.CAdES.detached" &&
            sig[0].reason == "" && sig[0].time == "D:20270101000000Z" && sig[0].coversRevision, "signed $sig")
        check(sig[0].certificates.size == 2 && sig[0].certificates[0].contentEquals(signerCertificate) &&
            sig[0].certificates[1].contentEquals(rootCertificate), "signature certificates")
        val info = CertificateInfo.of(signerCertificate)
        check(info.taxId == "12345678Z" && info.givenName == "Ana" && info.surnames == "García Pérez" &&
            info.keyType == SignatureKeyType.ECDSA && info.keyBits == 256 && info.qualified && info.qscd &&
            info.qualifiedTypes == CertificateInfo.QC_ESIGN &&
            info.keyUsage == (CertificateInfo.KEY_USAGE_DIGITAL_SIGNATURE or CertificateInfo.KEY_USAGE_NON_REPUDIATION),
            "certificate $info")
        check(CertificateInfo.of(rootCertificate).isCa, "root is a CA")
        val sc = doc.signingCheck()
        check(sc.signedCount == 1 && sc.certified == null && sc.maySign && !sc.mayCertify && sc.digestMismatches == 0 &&
            sc.firstNotAllowed == null, "signing check $sc")
        // the bytes hold; the value given is not a signature of them
        check(sig[0].digest == CheckResult.PASSED && sig[0].value == CheckResult.FAILED &&
            sig[0].signingCertificate == CheckResult.PASSED, "signature checks ${sig[0]}")
        check(sc.valueFailures == 1 && sc.firstValueFailure == 0 && sc.valuesUnchecked == 0, "value check $sc")
        check(runCatching { CertificateInfo.of(byteArrayOf(0x30, 0)) }.isFailure, "not a certificate")
        // visible, on a new page, with an image and the tax id masked
        val pagesBefore = doc.pageCount
        fun clearIds() = Regex("12345678Z").findAll(String(file.readBytes(), Charsets.ISO_8859_1)).count()
        val idsBefore = clearIds()
        fun signVisible(rotation: Int) = doc.prepareSignature(
            SigningOptions(
                signerCertificate, SignatureKeyType.ECDSA, listOf(rootCertificate), rect = floatArrayOf(10f, 10f, 90f, 40f),
                appearance = SignatureAppearance(
                    text = "\$\$SUBJECTCN\$\$", rotation = rotation, maskTaxIds = true, utcOffsetMinutes = 60,
                    image = StampImage.Rgba(byteArrayOf(-1, 0, 0, -1), 1, 1),
                ),
                pages = SignaturePages.NewPage,
            ),
        ).use { s ->
            s.setSignature(ByteArray(64) { 0x21 }, rawEcdsa = true)
            s.write(doc, file.path)
        }
        expectStatus(Status.ARGUMENT, "a rotation of 45") { signVisible(45) }
        signVisible(270)
        val visible = doc.signatures().signatures
        check(doc.pageCount == pagesBefore + 1 && visible.size == 2 && visible[1].widgets.size == 1 &&
            visible[1].widgets[0].page == pagesBefore, "visible signature on a new page $visible")
        check(clearIds() == idsBefore, "tax id masked")
        // long-term: what the signatures need, a time-stamp request, a document time-stamp session
        doc.validationData().use { v ->
            check(v.certificates.size == 2, "validation certificates")
            val needs = v.needs
            check(needs.size == 1 && needs[0].kind == ValidationNeed.Kind.REVOCATION &&
                needs[0].ocspUrl == "http://ocsp.example.test" && needs[0].issuerUrl == null, "needs $needs")
            check(v.request(0)?.get(0) == 0x30.toByte() && v.request(7) == null, "OCSP request")
            expectStatus(Status.FORMAT, "not an answer") { v.add(byteArrayOf(1, 2)) }
            v.apply(doc)
            expectStatus(Status.ARGUMENT, "nothing more to add") { v.apply(doc) }
        }
        doc.save(file.path)
        doc.prepareTimestamp(field = "Archive").use { t ->
            check(t.timestampRequest?.get(0) == 0x30.toByte() && t.digest.isEmpty(), "time-stamp request")
            expectStatus(Status.FORMAT, "not a reply") { t.setTimestamp(byteArrayOf(1)) }
        }
        check(doc.signatures().signatures.none { it.timestamped }, "no time-stamps")
    }
    ctx.open(file.path).use { check(it.signatures().signatures.size == 2, "signed file opened again") }
    file.delete()
}

// A one-page form with an empty text field "Name", and an incremental update that sets it to "Ana".
private fun revisedPdf(): Pair<ByteArray, Int> {
    val base = pdf(
        "<< /Type /Catalog /Pages 2 0 R /AcroForm << /Fields [4 0 R] >> >>",
        "<< /Type /Pages /Kids [3 0 R] /Count 1 >>",
        "<< /Type /Page /Parent 2 0 R /MediaBox [0 0 200 200] /Annots [4 0 R] >>",
        "<< /FT /Tx /T (Name) /Subtype /Widget /Rect [10 150 90 170] /P 3 0 R >>",
    )
    val text = String(base, Charsets.ISO_8859_1)
    val prev = text.substring(text.lastIndexOf("startxref") + 9).trim().lines().first().trim()
    val out = ByteArrayOutputStream()
    out.write(base)
    val obj = out.size()
    out.write(latin1("4 0 obj\n<< /FT /Tx /T (Name) /Subtype /Widget /Rect [10 150 90 170] /P 3 0 R /V (Ana) >>\nendobj\n"))
    val xref = out.size()
    out.write(latin1("xref\n4 1\n%010d 00000 n \ntrailer\n<< /Size 5 /Root 1 0 R /Prev $prev >>\n".format(obj)))
    out.write(latin1("startxref\n$xref\n%%EOF\n"))
    return out.toByteArray() to base.size
}

private fun testRevisions(ctx: Context) {
    val (bytes, baseSize) = revisedPdf()
    val doc = ctx.open(bytes)
    val revs = doc.revisions()
    check(revs.size == 2, "revisions ${revs.size}")
    if (revs.size == 2) {
        check(revs[0].length == baseSize.toLong(), "revision 0 ${revs[0]}, base $baseSize")
        check(revs[1] == Revision(bytes.size.toLong(), 1, 0), "revision 1 ${revs[1]}, size ${bytes.size}")
    }
    check(doc.formFields().firstOrNull { it.name == "Name" }?.value == "Ana", "current field value")
    expectStatus(Status.ARGUMENT, "revision out of range") { doc.openRevision(2) }
    expectStatus(Status.ARGUMENT, "negative revision") { doc.openRevision(-1) }
    val first = doc.openRevision(0)
    doc.close() // the revision keeps the data alive
    first.use {
        val name = it.formFields().firstOrNull { f -> f.name == "Name" }
        check(name != null && name.value == "", "revision 0 field ${name?.value}")
        check(it.revisions().size == 1, "revision 0 revisions ${it.revisions()}")
        check(it.pageCount == 1, "revision 0 pages")
    }
    ctx.open(samplePdf()).use { check(it.revisions().size == 1, "single revision") }
}

// ---- structure, images and text details -----------------------------------------------------------------

private fun taggedPdf(): ByteArray = pdf(
    "<< /Type /Catalog /Pages 2 0 R /MarkInfo << /Marked true >> /StructTreeRoot 5 0 R /Lang (en-US) >>",
    "<< /Type /Pages /Kids [3 0 R] /Count 1 >>",
    "<< /Type /Page /Parent 2 0 R /MediaBox [0 0 600 800] /Contents 4 0 R /StructParents 0 /Resources << " +
        "/Font << $HELV >> /XObject << /Im0 10 0 R >> /Properties << /fig << /MCID 2 >> >> >> >>",
    stream("", "/H1 << /MCID 0 >> BDC BT /F1 20 Tf 40 700 Td (Title) Tj ET EMC " +
        "/P << /MCID 1 >> BDC BT /F1 10 Tf 40 680 Td (Body text) Tj ET EMC " +
        "/Figure /fig BDC q 100 0 0 50 40 500 cm /Im0 Do Q EMC " +
        "/Artifact BMC BT /F1 8 Tf 40 20 Td (Footer) Tj ET EMC"),
    "<< /Type /StructTreeRoot /K 6 0 R /RoleMap << /Heading1 /H1 /MyPara /Para /Para /P >> >>",
    "<< /Type /StructElem /S /Document /P 5 0 R /K [7 0 R 8 0 R 9 0 R] >>",
    "<< /Type /StructElem /S /Heading1 /P 6 0 R /Pg 3 0 R /K 0 /T (Intro) >>",
    "<< /Type /StructElem /S /MyPara /P 6 0 R /Pg 3 0 R /K [1 << /Type /OBJR /Obj 11 0 R >>] /Lang (es-ES) " +
        "/ActualText (Body text!) >>",
    "<< /Type /StructElem /S /Figure /P 6 0 R /Pg 3 0 R /K [<< /Type /MCR /MCID 2 >> 6 0 R] /Alt (A chart) " +
        "/A << /O /Layout /BBox [140 550 40 500] >> >>",
    stream("/Type /XObject /Subtype /Image /Width 2 /Height 2 /ColorSpace /DeviceGray /BitsPerComponent 8",
        byteArrayOf(-128, -128, -128, -128)),
    "<< /Type /Annot /Subtype /Link /Rect [0 0 1 1] >>",
)

private fun testStructure(ctx: Context) {
    ctx.open(taggedPdf()).use { doc ->
        val s = doc.structure()
        val e = s.elements
        check(s.marked && e.size == 4, "structure ${e.size}")
        if (e.size == 4) {
            check(e[0].type == "Document" && e[0].role == "Document" && e[0].parent == null && e[0].items.size == 3 &&
                e[0].lang == "en-US", "element 0 ${e[0]}")
            check(e[1].type == "Heading1" && e[1].role == "H1" && e[1].title == "Intro" && e[1].parent == 0 &&
                e[1].depth == 1 && e[1].page == 0, "element 1 ${e[1]}")
            check(e[2].role == "P" && e[2].lang == "es-ES" && e[2].actualText == "Body text!" && e[2].items.size == 2,
                "element 2 ${e[2]}")
            check(e[2].items[0].let { it.kind == StructItemKind.CONTENT && it.mcid == 1 && it.page == 0 } &&
                e[2].items[1].let { it.kind == StructItemKind.OBJECT && it.objectNumber == 11L }, "element 2 items")
            check(e[3].role == "Figure" && e[3].alt == "A chart" && e[3].hasBbox && e[3].x0 == 40.0 && e[3].y0 == 500.0 &&
                e[3].x1 == 140.0 && e[3].y1 == 550.0 && e[3].items.size == 1 && !e[3].items[0].inForm, "figure ${e[3]}")
            check(e[0].items[2].kind == StructItemKind.ELEMENT && e[0].items[2].element == 3, "child element item")
        }
        doc.loadPage(0).use { page ->
            page.text().use { t ->
                val body = t.findMcid(1)
                check(body != null && t.string(body.index, body.count) == "Body text", "marked content 1")
                val title = t.findMcid(0)
                check(title != null && t.string(title.index, title.count) == "Title", "marked content 0")
                check(t.findMcid(2) == null, "no text with mcid 2")
                val footer = t.find("Footer")
                check(footer != null && t.char(footer.index).mcid == -1, "artifact without mcid")
                if (body != null) check(t.char(body.index).mcid == 1, "char mcid")
                val blocks = t.blocks()
                check(blocks.any { it.kind == BlockKind.HEADING && it.element == 1 }, "heading block from the structure $blocks")
            }
            val images = page.images()
            check(images.size == 1 && images[0].mcid == 2, "image mcid $images")
        }
    }
    ctx.open(samplePdf()).use { doc ->
        val s = doc.structure()
        check(!s.marked && s.elements.isEmpty(), "untagged structure")
    }
}

private fun testImages(ctx: Context) {
    val gray = ByteArray(16) { (it * 16).toByte() }
    val bytes = pages(
        listOf("q 200 0 0 200 100 150 cm /Im0 Do Q q 1 0 0 1 400 600 cm /Fm0 Do Q"),
        "/XObject << /Im0 5 0 R /Fm0 6 0 R >>",
        listOf(
            stream("/Type /XObject /Subtype /Image /Width 4 /Height 4 /ColorSpace /DeviceGray /BitsPerComponent 8", gray),
            stream("/Type /XObject /Subtype /Form /BBox [0 0 1 1] /Matrix [50 0 0 25 0 0] /Resources << /XObject << /Im0 5 0 R >> >>",
                "/Im0 Do"),
        ),
    )
    ctx.open(bytes).use { doc ->
        doc.loadPage(0).use { page ->
            val im = page.images()
            check(im.size == 2, "images ${im.size}")
            if (im.size == 2) {
                check(im[0].x0 == 100.0 && im[0].y0 == 150.0 && im[0].x1 == 300.0 && im[0].y1 == 350.0 && im[0].width == 4 &&
                    im[0].height == 4 && !im[0].stencil && im[0].mcid == -1, "image 0 ${im[0]}")
                check(im[1].x0 == 400.0 && im[1].y0 == 600.0 && im[1].x1 == 450.0 && im[1].y1 == 625.0, "image 1 ${im[1]}")
                check(im[1].matrix[0] == 50.0 && im[1].matrix[3] == 25.0 && im[1].matrix[4] == 400.0 && im[1].matrix[5] == 600.0,
                    "image 1 matrix")
            }
        }
    }
    ctx.open(samplePdf()).use { doc -> doc.loadPage(0).use { check(it.images().isEmpty(), "no images") } }
}

private fun testOcr(ctx: Context) {
    fun word(text: String, x0: Double, x1: Double) = OcrWord(text, Quad(x0, 10.0, x1, 10.0, x1, 25.0, x0, 25.0), 0.9f)
    var seen = ""
    val fake = TextRecognizer { image, languages, _ ->
        seen = "${image.width}x${image.height} ${image.pixels.size} $languages"
        listOf(word("Zebra", 10.0, 60.0), word("Quokka", 70.0, 130.0))
    }
    ctx.open(samplePdf()).use { doc ->
        val b = doc.pageBox(0)
        check(doc.ocrInfo(0) == null, "no OCR layer at first")
        val done = doc.ocr(0, 1, fake, "Fake", "1.0", resolution = 1.0, languages = "en", pages = OcrPages.ALL)
        val w = Math.ceil(b.width).toInt()
        check(done == 1 && seen.startsWith("${w}x") && seen.endsWith(" en"), "OCR done $done, image $seen")
        doc.loadPage(0).use { page ->
            page.text().use { t -> check(t.string().contains("Zebra") && t.string().contains("Quokka"), "OCR text") }
        }
        val info = doc.ocrInfo(0)
        check(info != null && info.provider == "Fake" && info.version == "1.0" && info.words == 2 &&
            info.languages == "en" && !info.deterministic, "OCR info $info")
        doc.removeOcr(0)
        check(doc.ocrInfo(0) == null, "OCR layer removed")

        expectThrows<ArithmeticException>("OCR: recogniser throws") {
            doc.ocr(0, 1, { _, _, _ -> throw ArithmeticException("no") }, "Fake", resolution = 1.0, pages = OcrPages.ALL)
        }
        expectStatus(Status.UNSUPPORTED, "OCR: recogniser fails") {
            doc.ocr(0, 1, { _, _, _ -> throw LeyendaException(Status.UNSUPPORTED, "no") }, "Fake", resolution = 1.0,
                pages = OcrPages.ALL)
        }
        check(doc.ocrInfo(0) == null, "no OCR layer after failures")
        expectStatus(Status.ARGUMENT, "OCR: no name") { doc.ocr(0, 1, fake, "", pages = OcrPages.ALL) }
    }
}

private fun testScanCrop(ctx: Context) {
    ctx.open(samplePdf()).use { doc ->
        doc.loadPage(0).use { page ->
            val b = page.box
            val c = page.scanCrop()
            check(c.x1 > c.x0 && c.y1 > c.y0 && c.x0 >= b.x0 && c.y0 >= b.y0 && c.x1 <= b.x1 && c.y1 <= b.y1,
                "scan crop $c in $b")
            expectStatus(Status.ARGUMENT, "scan crop: negative margin") { page.scanCrop(margin = -1.0) }
        }
        val crops = doc.scanCrops(0, 1)
        check(crops.size == 1 && crops[0].x1 > crops[0].x0 && crops[0].y1 > crops[0].y0, "scan crops $crops")
        expectStatus(Status.ARGUMENT, "scan crops: none") { doc.scanCrops(0, 0) }
        expectStatus(Status.ARGUMENT, "scan crops: out of range") { doc.scanCrops(0, doc.pageCount + 1) }
    }
}

private fun testContentBox(ctx: Context) {
    val bytes = pages(listOf("0.93 0.88 0.72 rg 0 0 600 800 re f 0 g 100 200 50 60 re f", "0.9 g 0 0 600 800 re f"), "")
    ctx.open(bytes).use { doc ->
        doc.loadPage(0).use { page ->
            val b = page.contentBox(resolution = 4.0)
            check(b != null && Math.abs(b.x0 - 100) <= 0.25 && Math.abs(b.y0 - 200) <= 0.25 &&
                Math.abs(b.x1 - 150) <= 0.25 && Math.abs(b.y1 - 260) <= 0.25, "content box $b")
            var threw = false
            try { page.contentBox(threshold = 0) } catch (e: LeyendaException) { threw = true }
            check(threw, "content box threshold 0 throws")
        }
        doc.loadPage(1).use { check(it.contentBox() == null, "content box of an empty page") }
    }
}

private fun testDiff(ctx: Context) {
    ctx.open(pages(listOf("0 0 1 rg 20 20 60 40 re f", "0 0 1 rg 20 20 60 40 re f 0 g 100 100 30 30 re f"), "")).use { doc ->
        doc.loadPage(0).use { a ->
            doc.loadPage(1).use { b ->
                check(a.diff(a).regions.isEmpty(), "diff: same page")
                val d = a.diff(b)
                check(d.regions.size == 1 && d.regions[0].kind == DiffKind.ADDED, "diff: one region added")
                val r = d.regions[0]
                check(Math.abs(r.x0 - 100) < 0.75 && Math.abs(r.y1 - 130) < 0.75 && r.pixels == 60 * 60, "diff: region $r")
                check(d.mask.size == d.width * d.height && d.mask.count { it.toInt() == 2 } == 3600, "diff: mask")
                check(b.diff(a).regions.single().kind == DiffKind.REMOVED, "diff: removed")
                var threw = false
                try {
                    a.diff(b, DiffOptions(threshold = 0))
                } catch (e: LeyendaException) {
                    threw = true
                }
                check(threw, "diff: bad threshold")
            }
        }
    }
}

private fun testHandwriting(ctx: Context) {
    // joined-up writing: words of loops (a prolate cycloid) whose heights and baseline wander
    var seed = 7
    fun rnd(): Double {
        seed = seed * 1103515245 + 12345
        return ((seed ushr 16) and 0x7fff) / 32767.0
    }
    val cursive = StringBuilder("0.1 0.2 0.7 RG 1 w 1 J 1 j ")
    var x = 40.0
    for (w in 0 until 5) {
        val loops = 3 + (rnd() * 4).toInt()
        val drift = (rnd() - 0.5) * 3
        for (i in 0..loops * 16) {
            val t = i * 2 * Math.PI / 16
            val h = 5 + 3 * Math.sin(t * 0.37 + w) + 2 * rnd()
            cursive.append(String.format(java.util.Locale.ROOT, if (i == 0) "%.2f %.2f m " else "%.2f %.2f l ",
                x + 1.1 * t - 2.2 * Math.sin(t), 150 + drift * t / (loops * 6.28) + h * 0.5 * (1 - Math.cos(t))))
        }
        cursive.append("S ")
        x += 1.1 * loops * 6.28 + 9
    }
    // print in a Type 3 font of stroked letter shapes (drawn without substitute fonts)
    val lower = "abcdefghijklmnopqrstuvwxyz".map { if (it in "bdfhklt") "/t" else "/x" }.joinToString(" ")
    val font = "/F1 << /Type /Font /Subtype /Type3 /FontBBox [0 0 1000 1000] /FontMatrix [0.001 0 0 0.001 0 0] " +
        "/CharProcs << /x 5 0 R /t 6 0 R /sp 7 0 R >> /Encoding << /Type /Encoding /Differences [32 /sp 65 " +
        List(26) { "/t" }.joinToString(" ") + " 97 $lower] >> /FirstChar 32 /LastChar 122 " +
        "/Widths [${(32..122).joinToString(" ") { if (it == 32) "280" else "560" }}] >>"
    val glyphs = listOf<Any>(
        stream("", "560 0 0 0 480 520 d1 60 0 70 520 re f 350 0 70 520 re f 60 450 360 70 re f"),
        stream("", "560 0 0 0 480 720 d1 60 0 70 720 re f 350 0 70 520 re f 60 450 360 70 re f"),
        stream("", "280 0 d0"),
    )
    val text = "BT /F1 12 Tf 40 250 Td (The quick brown fox jumps) Tj 0 -20 Td (over the lazy dog again) Tj " +
        "0 -20 Td (and runs into the woods) Tj ET"
    ctx.open(pages(listOf("$text $cursive"), "/Font << $font >>", glyphs)).use { doc ->
        doc.loadPage(0).use { page ->
            check(page.handwriting().isEmpty(), "handwriting: none on a page that is not a scan")
            val r = page.handwriting(resolution = 3.0, allPages = true)
            check(r.any { !it.handwritten && Math.abs((it.rect.y0 + it.rect.y1) / 2 - 254) < 6 }, "print found: $r")
            // the printed rows span y 208 to 262
            check(r.none { it.handwritten && it.rect.y1 > 208 && it.rect.y0 < 262 }, "no handwriting over print: $r")
            check(r.all { it.rect.x0 <= it.rect.x1 && it.rect.y0 <= it.rect.y1 && it.confidence in 0.5f..1f },
                "handwriting regions well-formed: $r")
            expectStatus(Status.ARGUMENT, "handwriting: bad resolution") { page.handwriting(resolution = -1.0) }
        }
    }
}

private fun testImageTextLines(ctx: Context) {
    ctx.open(pages(listOf("1 0 0 rg 0 0 300 400 re f"), "")).use { doc ->
        doc.loadPage(0).use { page ->
            check(page.imageTextLines().lines.isEmpty(), "image text lines: none on shapes")
            expectStatus(Status.ARGUMENT, "image text lines: bad resolution") { page.imageTextLines(resolution = 0.0) }
        }
    }
    val grey = ByteArray(400 * 120) { 230.toByte() }
    for (r in 0 until 3) {  // baselines at rows 30, 65, 100; a space every sixth mark
        var x = 10
        for (k in 0 until 24) {
            val h = if (k % 5 == 1) 18 else 12
            val wd = 2 + k % 3
            for (y in 30 + 35 * r - h until 30 + 35 * r) grey.fill(20, y * 400 + x, y * 400 + x + wd)
            x += wd + if (k % 6 == 5) 12 else 3
        }
    }
    val t = ImageTextLines.fromGrey(grey, 400, 120, 400)
    check(t.lines.size == 3 && t.words.size == 12, "image text lines: ${t.lines.size} lines, ${t.words.size} words")
    val l = t.lines[1]
    check(l.firstWord == 4 && l.wordCount == 4 && t.words[4].line == 1, "image text lines: words of line 1")
    check(l.by0 > 64 && l.by0 < 66 && l.xHeight > 11 && l.xHeight < 13, "image text lines: baseline $l")
    expectStatus(Status.ARGUMENT, "image text lines: stride too small") { ImageTextLines.fromGrey(grey, 400, 120, 100) }
    expectStatus(Status.ARGUMENT, "image text lines: pixels too few") { ImageTextLines.fromGrey(grey, 400, 121, 400) }
}

private fun testLoader(ctx: Context) {
    val big = StringBuilder("0 0 1 RG ")
    var i = 0
    while (big.length < 300_000) { big.append("${i % 600} ${(i * 7) % 800} m ${(i * 3) % 600} ${(i * 11) % 800} l S\n"); i++ }
    val bytes = pages(listOf("1 0 0 rg 100 100 200 200 re f", "0 1 0 rg 100 100 200 200 re f", big.toString()), "")
    ctx.open(bytes).use { whole ->
        ctx.loader(bytes.size.toLong()).use { loader ->
            fun serve(): Boolean {
                val need = loader.needed
                for (r in need) loader.add(r.offset, bytes, r.offset.toInt(), r.length.toInt())
                return need.isNotEmpty()
            }
            var doc: Document? = null
            for (k in 0 until 32) {
                doc = loader.open()
                if (doc != null || !serve()) break
            }
            check(doc != null, "loader: opened")
            doc!!.use { d ->
                var threw: Status? = null
                try {
                    d.loadPage(2).close()
                } catch (e: LeyendaException) {
                    threw = e.status
                }
                check(threw == Status.PENDING, "loader: page not ready yet")
                for (k in 0 until 32) if (d.isPageReady(1) || !serve()) break
                check(d.isPageReady(1), "loader: page ready")
                check(loader.received < bytes.size / 2 && !loader.isComplete, "loader: part of the file ${loader.received}")
                val a = d.loadPage(1).use { it.render(60) }
                val b = whole.loadPage(1).use { it.render(60) }
                check(a.pixels.contentEquals(b.pixels), "loader: same drawing")
                loader.add(0, bytes)
                check(loader.isComplete && loader.needed.isEmpty() && d.isPageReady(2), "loader: complete")
            }
        }
    }
}

private fun testDisplayProfile(ctx: Context) {
    val srgb = java.awt.color.ICC_Profile.getInstance(java.awt.color.ColorSpace.CS_sRGB).data
    val linear = java.awt.color.ICC_Profile.getInstance(java.awt.color.ColorSpace.CS_LINEAR_RGB).data
    DisplayProfile.create(srgb).use { p -> check(p.isSrgb && p.color(0x808080) == 0x808080, "display: sRGB unchanged") }
    DisplayProfile.create(linear).use { p ->
        val grey = p.color(0x808080)
        check(!p.isSrgb && Math.abs((grey and 0xff) - 0x37) <= 2 && grey == (grey and 0xff) * 0x010101, "display: linear grey ${Integer.toHexString(grey)}")
        ctx.open(pages(listOf("0.5 g 0 0 600 800 re f"), "")).use { doc ->
            doc.loadPage(0).use { page ->
                val bm = page.render(10, 1.0, RenderOptions(format = PixelFormat.RGBA, display = p))
                check(Math.abs((bm.pixels[0].toInt() and 0xff) - (grey and 0xff)) <= 1, "display: rendered grey")
            }
        }
    }
    var threw = false
    try {
        DisplayProfile.create(ByteArray(200))
    } catch (e: LeyendaException) {
        threw = true
    }
    check(threw, "display: not a profile")
}

private fun testMeasurement(ctx: Context) {
    val vp = "/VP [<< /Type /Viewport /BBox [0 0 300 300] /Name (Plan) /Measure << /Type /Measure /Subtype /RL " +
        "/R (1 in = 36 ft) /X [<< /U (ft) /C 0.5 >>] /D [<< /U (ft) /C 0.5 >>] /A [<< /U (sq ft) /C 0.25 >>] >> >> " +
        "<< /Type /Viewport /BBox [300 300 600 700] /Name (Map) /Measure << /Type /Measure /Subtype /GEO " +
        "/LPTS [0 1 0 0 1 0 1 1] /GPTS [41 2 40 2 40 3 41 3] /PDU [/KM /SQKM /DEG] >> >>]"
    val pdf = pdf("<< /Type /Catalog /Pages 2 0 R >>", "<< /Type /Pages /Kids [3 0 R] /Count 1 >>",
        "<< /Type /Page /Parent 2 0 R /MediaBox [0 0 600 800] $vp >>")
    ctx.open(pdf).use { doc ->
        doc.loadPage(0).use { page ->
            val vps = page.viewports()
            check(vps.size == 2 && vps[0].kind == MeasureKind.SCALE && vps[0].ratio == "1 in = 36 ft" && vps[1].lengthUnits == "km", "measure: viewports $vps")
            check(page.viewportAt(400.0, 400.0) == 1, "measure: viewport at")
            val len = page.measureLength(doubleArrayOf(0.0, 0.0, 30.0, 40.0))
            check(len.kind == MeasureKind.SCALE && Math.abs(len.value - 25) < 1e-9 && len.units == "ft", "measure: length $len")
            check(Math.abs(page.measureArea(doubleArrayOf(0.0, 0.0, 30.0, 0.0, 30.0, 40.0)).value - 150) < 1e-9, "measure: area")
            val p = page.measurePoint(450.0, 700.0)
            check(p.kind == MeasureKind.GEO && Math.abs(p.latitude - 41) < 1e-9 && Math.abs(p.longitude - 2.5) < 1e-9, "measure: point $p")
            val q = page.pointAt(40.5, 2.5, 1)
            check(Math.abs(q.first - 450) < 1e-9 && Math.abs(q.second - 500) < 1e-9, "measure: geo to point $q")
            check(Math.abs(page.measureLength(doubleArrayOf(300.0, 700.0, 300.0, 300.0)).value - 111.0443) < 0.0005, "measure: meridian")
        }
    }
}

private fun testSnap(ctx: Context) {
    ctx.open(pages(listOf("50 50 m 150 150 l S 50 150 m 150 50 l S"), "")).use { doc ->
        doc.loadPage(0).use { page ->
            val c = page.snap(103.0, 98.0, 6.0)
            check(c != null && c.kind == SnapPoint.Kind.INTERSECTION && Math.abs(c.x - 100) < 1e-9 && Math.abs(c.y - 100) < 1e-9, "snap: crossing $c")
            check(page.snap(53.0, 52.0, 6.0)?.kind == SnapPoint.Kind.ENDPOINT, "snap: endpoint")
            check(page.snap(103.0, 98.0, 6.0, setOf(SnapPoint.Kind.ENDPOINT)) == null, "snap: kinds")
            check(page.snap(300.0, 300.0, 6.0) == null, "snap: nothing")
        }
    }
}

private fun testObjectAt(ctx: Context) {
    ctx.open(pages(listOf("1 0 0 rg 100 100 50 50 re f 0 0 1 RG 3 w 0 125 m 200 125 l S"), "")).use { doc ->
        doc.loadPage(0).use { page ->
            val line = page.objectAt(120.0, 126.0)
            check(line != null && line.kind == PageObject.Kind.PATH && line.stroked && line.strokeColor == 0xFF0000FF.toInt() &&
                Math.abs(line.lineWidth - 3) < 1e-9, "object at: line $line")
            val sq = page.objectAt(120.0, 140.0)
            check(sq != null && sq.filled && sq.fillColor == 0xFFFF0000.toInt() && sq.layer == null, "object at: square $sq")
            check(page.objectAt(300.0, 300.0) == null, "object at: nothing")
            check(page.objectAt(205.0, 125.0, 6.0) != null, "object at: tolerance")
        }
    }
}

private fun testThumbnails(ctx: Context) {
    val bytes = pdf(
        "<< /Type /Catalog /Pages 2 0 R >>",
        "<< /Type /Pages /Kids [3 0 R 4 0 R 5 0 R 6 0 R] /Count 4 >>",
        "<< /Type /Page /Parent 2 0 R /MediaBox [0 0 40 20] /Thumb 7 0 R >>",
        "<< /Type /Page /Parent 2 0 R /MediaBox [0 0 40 20] >>",
        "<< /Type /Page /Parent 2 0 R /MediaBox [0 0 40 20] /Thumb 8 0 R >>",
        "<< /Type /Page /Parent 2 0 R /MediaBox [0 0 40 20] /Thumb 9 0 R >>",
        stream("/Width 2 /Height 1 /ColorSpace /DeviceRGB /BitsPerComponent 8", "\u00ff\u0000\u0000\u0000\u0000\u00ff"),
        stream("/Width 2 /Height 1 /ColorSpace [/Indexed /DeviceRGB 1 <00ff00ffffff>] /BitsPerComponent 8", "\u0000\u0001"),
        stream("/Width 2 /Height 1 /ColorSpace /DeviceRGB /BitsPerComponent 8", ""),
    )
    ctx.open(bytes).use { doc ->
        check(doc.thumbnailSize(0) == ImageSize(2, 1), "thumbnail size ${doc.thumbnailSize(0)}")
        check(doc.thumbnailSize(1) == null, "no thumbnail size")
        expectStatus(Status.ARGUMENT, "thumbnail size out of range") { doc.thumbnailSize(4) }
        val t = doc.thumbnail(0, 2, 1, PixelFormat.RGBA)
        check(t != null && t.width == 2 && t.height == 1 && t.format == PixelFormat.RGBA &&
            hex(t.pixels) == "ff0000ff0000ffff", "thumbnail pixels ${t?.let { hex(it.pixels) }}")
        check(t != null && t.argb().contentEquals(intArrayOf(0xFFFF0000.toInt(), 0xFF0000FF.toInt())), "thumbnail argb")
        val indexed = doc.thumbnail(2, 2, 1, PixelFormat.RGBA)
        check(indexed != null && hex(indexed.pixels) == "00ff00ffffffffff", "indexed thumbnail ${indexed?.let { hex(it.pixels) }}")
        check(doc.thumbnail(1, 2) == null, "no thumbnail")
        expectStatus(Status.FORMAT, "thumbnail without data") { doc.thumbnail(3, 2) }
        expectStatus(Status.ARGUMENT, "thumbnail out of range") { doc.thumbnail(4, 2) }
        expectThrows<IllegalArgumentException>("thumbnail width 0") { doc.thumbnail(0, 0) }
        val wide = doc.thumbnail(0, 4)
        check(wide != null && wide.width == 4 && wide.height == 2 && wide.format == PixelFormat.RGBA_PREMULTIPLIED,
            "default height ${wide?.width} x ${wide?.height}")
        check(doc.thumbnail(0, 3)?.height == 2, "default height rounded")
        check(doc.thumbnail(0, 1)?.height == 1, "default height at least 1")
    }
}

private fun testTextDetails(ctx: Context) {
    val bytes = pages(
        listOf("BT /F1 20 Tf 72 700 Td [(Hello) -400 (World)] TJ ( again) Tj 0 -24 Td (second line) Tj " +
            "0 -200 Td (Far \\351t\\351) Tj ET"),
        "/Font << $HELV >>",
    )
    ctx.open(bytes).use { doc ->
        val t = doc.loadPage(0).use { it.text() }
        t.use {
            check(t.string() == "Hello World again\nsecond line\n\nFar été", "text '${t.string()}'")
            val c = t.char(0)
            check(c.codePoint == 'H'.code && Math.abs(c.quad.x0 - 72) < 0.01 && Math.abs(c.quad.y0 - 696) < 1.5 &&
                c.quad.y3 > 710 && c.quad.x1 > 80 && c.quad.x1 < 90 && Math.abs(c.fontSize - 20) < 0.01 && c.line == 0,
                "char 0 $c")
            val space = t.char(5)
            check(space.codePoint == ' '.code && space.flags and TextChar.SYNTHETIC != 0, "synthetic space $space")
            val second = t.find("second")!!.index
            check(t.char(second).line == 1 && t.char(second).block == 0, "second line")
            val far = t.find("far")!!.index
            check(t.char(far).line == 2 && t.char(far).block == 1, "second block")
            val all = t.chars()
            check(all.size == t.count && all[0] == c && all[far] == t.char(far), "all chars")
            check(t.chars(t.count - 2, 10).size == 2 && t.chars(-5, 6).size == 1 && t.chars(0, 0).isEmpty(), "char ranges")
            expectStatus(Status.ARGUMENT, "char out of range") { t.char(t.count) }
            check(String(Character.toChars(all[far + 4].codePoint)) == "é", "Latin-1 code point")

            val font = t.font(c.font)
            check(font != null && font.name.contains("Helvetica") && !font.bold && !font.italic, "font $font")
            check(t.font(-1) == null && t.font(1000) == null, "font out of range")

            val w = t.find("world")!!.index
            val wc = t.char(w)
            check(t.hit((wc.quad.x0 + wc.quad.x2) / 2, (wc.quad.y0 + wc.quad.y2) / 2) == w, "hit W")
            check(t.hit(300.0, 400.0, 5.0) == null && t.hit(71.0, 705.0, 5.0) == 0, "hit near and far")
            check(t.word(w + 2) == TextRange(w, 5), "word ${t.word(w + 2)}")
            check(t.word(5) == null, "no word at a space")

            val from = t.find("again")!!.index
            val sel = t.selection(from, t.find("line")!!.index + 4 - from)
            check(sel.size == 2 && sel[1].y0 < sel[0].y0 - 20, "selection $sel")
            check(t.selection(0, 0).isEmpty(), "empty selection")

            val blocks = t.blocks()
            check(blocks.size == 2 && blocks[0].first == 0 && blocks[1].first == far && blocks[1].count == 7 &&
                !blocks[0].rtl && blocks[0].table == -1 && blocks[0].element == -1, "blocks $blocks")
            check(blocks[0].x0 < 73 && blocks[0].y1 > 710 && Math.abs(blocks[0].fontSize - 20) < 0.01, "block geometry")
        }
    }
}

// ---- repairs, readers and descriptors ---------------------------------------------------------------------

private fun testRepairs(ctx: Context) {
    val bytes = samplePdf()
    ctx.open(bytes).use { doc ->
        doc.loadPage(0).use { check(it.problems == 0 && it.dropped == 0, "no problems") }
        check(doc.repairs().isEmpty(), "no repairs")
    }
    // Cut before the cross-reference table, with an unknown operator on page 1.
    val text = String(bytes, Charsets.ISO_8859_1)
    val damaged = latin1(text.substring(0, text.indexOf("xref\n")).replace(" rg", " zz"))
    ctx.open(damaged).use { doc ->
        check(doc.info.repaired, "repaired info")
        val r = doc.repairs()
        check(r.all { it.count > 0 } && r.map { it.code }.containsAll(listOf(RepairCode.XREF_REBUILT, RepairCode.TRAILER_MISSING)),
            "repairs $r")
        check(r.zipWithNext().all { (a, b) -> a.rawCode < b.rawCode }, "repairs in code order")
        doc.loadPage(0).use { check(it.problems == Page.PROBLEM_CONTENT_SYNTAX, "content syntax problem ${it.problems}") }
        doc.loadPage(1).use { check(it.problems == 0, "page without problems") }
    }
}

private class BytesReader(private val data: ByteArray, private val chunk: Int = 100) : DocumentReader {
    var closes = 0
    var reads = 0
    var fail = false
    var throwAt = -1L
    override val length: Long
        get() = data.size.toLong()

    override fun read(offset: Long, buffer: ByteBuffer): Int {
        ++reads
        if (fail) return 0
        if (throwAt in offset until offset + buffer.remaining()) throw IOException("read error at $throwAt")
        val n = minOf(buffer.remaining(), chunk, data.size - offset.toInt())
        buffer.put(data, offset.toInt(), n)
        return n
    }

    override fun close() {
        ++closes
    }
}

private fun testReader(ctx: Context) {
    val bytes = samplePdf()
    val reader = BytesReader(bytes)
    ctx.open(reader).use { doc ->
        check(doc.pageCount == 3 && doc.metadata("Title") == "Kotlin test", "document from a reader")
        check(reader.reads >= bytes.size / 100, "short reads: ${reader.reads}")
        doc.loadPage(0).use { p -> p.text().use { check(it.string().contains("widget"), "text from a reader") } }
    }
    check(reader.closes == 1, "reader closed once: ${reader.closes}")

    val failing = BytesReader(bytes).apply { fail = true }
    expectStatus(Status.IO, "failing reader") { ctx.open(failing) }
    check(failing.closes == 1, "failing reader closed")

    val throwing = BytesReader(bytes).apply { throwAt = 1000 }
    expectThrows<IOException>("reader exception") { ctx.open(throwing) }
    check(throwing.closes == 1, "throwing reader closed")

    val encrypted = BytesReader(encryptedPdf())
    expectStatus(Status.PASSWORD, "reader without password") { ctx.open(encrypted) }
    ctx.open(BytesReader(encryptedPdf()), "secret").use { check(it.info.encrypted, "encrypted from a reader") }

    // A reader whose close throws, read from another thread.
    val quiet = object : DocumentReader {
        override val length = bytes.size.toLong()
        override fun read(offset: Long, buffer: ByteBuffer): Int {
            val n = minOf(buffer.remaining(), bytes.size - offset.toInt())
            buffer.put(bytes, offset.toInt(), n)
            return n
        }
        override fun close() = throw IllegalStateException("ignored")
    }
    var count = 0
    thread { ctx.open(quiet).use { count = it.pageCount } }.join()
    check(count == 3, "reader on another thread, close exception ignored")

    val closedCtx = Context()
    closedCtx.close()
    val unused = BytesReader(bytes)
    expectThrows<IllegalStateException>("reader with a closed context") { closedCtx.open(unused) }
    check(unused.closes == 1, "reader closed when the context is closed")
}

// The POSIX descriptor of an open file, through reflection; null when it is not accessible.
private fun descriptorOf(fd: FileDescriptor): Int? {
    for (name in listOf("fd", "descriptor")) {
        try {
            val f = FileDescriptor::class.java.getDeclaredField(name)
            f.isAccessible = true
            return f.getInt(fd)
        } catch (_: Exception) {
        }
    }
    return null
}

private fun testFd(ctx: Context, file: File) {
    if (System.getProperty("os.name").orEmpty().startsWith("Windows")) return
    RandomAccessFile(file, "r").use { raf ->
        val fd = descriptorOf(raf.fd)
        check(fd != null, "file descriptor accessible")
        if (fd == null) return
        val doc = ctx.openFd(fd)
        raf.close() // the descriptor may be closed once the document is open
        doc.use {
            check(it.pageCount == 3, "document from a descriptor")
            it.loadPage(0).use { p -> check(p.render(30).argb()[19 * 30 + 1] == 0xFFFF0000.toInt(), "render from a descriptor") }
        }
    }
    expectStatus(Status.ARGUMENT, "bad descriptor") { ctx.openFd(-1) }
}

private fun testCancel(doc: Document) {
    CancelToken().use { cancel ->
        cancel.fire()
        expectStatus(Status.CANCELLED, "cancelled search") { doc.search("widget", cancel = cancel) }
        expectStatus(Status.CANCELLED, "cancelled chunks") { doc.chunks(cancel = cancel) }
        expectStatus(Status.CANCELLED, "cancelled page load") { doc.loadPage(0, cancel = cancel) }
        doc.loadPage(0).use { page ->
            expectStatus(Status.CANCELLED, "cancelled render") {
                page.render(300, options = RenderOptions(cancel = cancel))
            }
        }
        expectStatus(Status.CANCELLED, "cancelled tool call") { doc.callTool("search", "{\"query\":\"widget\"}", cancel) }
        cancel.reset()
        check(doc.search("widget", cancel = cancel).size == 3, "search after reset")
        doc.loadPage(0, cancel = cancel).use { it.render(100, options = RenderOptions(cancel = cancel)) }
    }
}

private fun testPasswords(ctx: Context) {
    val pdf = encryptedPdf()
    expectStatus(Status.PASSWORD, "no password") { ctx.open(pdf) }
    expectStatus(Status.PASSWORD, "wrong password") { ctx.open(pdf, "wrong") }
    for (password in listOf("secret", "owner")) {
        ctx.open(pdf, password).use { doc ->
            val info = doc.info
            check(info.encrypted && info.permissions == -44, "encrypted info $info")
            check(doc.pageLabel(0) == null, "no page label")
            doc.loadPage(0).use { page -> page.text().use { check(it.string().contains("Confidential widget"), "decrypted text") } }
        }
    }
    expectStatus(Status.FORMAT, "not a PDF") { ctx.open(byteArrayOf(1, 2, 3)) }
    expectStatus(Status.IO, "missing file") { ctx.open(File("no-such-dir", "no-such-file.pdf").path) }
    expectThrows<IllegalArgumentException>("NUL in a path") { ctx.open("a\u0000b.pdf") }
}

private fun testClosed(bytes: ByteArray) {
    val ctx = Context(threads = 2)
    val doc = ctx.open(bytes)
    ctx.close()
    ctx.close()
    check(ctx.isClosed, "context closed")
    expectThrows<IllegalStateException>("open with a closed context") { ctx.open(bytes) }
    check(doc.pageCount == 3, "a document outlives its context")
    val page = doc.loadPage(0)
    doc.close()
    expectThrows<IllegalStateException>("closed document info") { doc.info }
    expectThrows<IllegalStateException>("closed document page") { doc.loadPage(0) }
    expectThrows<IllegalStateException>("closed document search") { doc.search("widget") }
    expectThrows<IllegalStateException>("closed document tool") { doc.callTool("outline") }
    val text = page.text()
    check(page.render(60).width == 60, "a page outlives its document")
    page.close()
    expectThrows<IllegalStateException>("closed page render") { page.render(60) }
    expectThrows<IllegalStateException>("closed page text") { page.text() }
    check(text.string().contains("widget"), "text outlives its page")
    text.close()
    val cancel = CancelToken()
    cancel.close()
    expectThrows<IllegalStateException>("closed cancel token") { cancel.fire() }
    ctx.close()
}

private fun testThreads(bytes: ByteArray) {
    Context().use { ctx ->
        ctx.open(bytes).use { doc ->
            val expectedText = doc.loadPage(0).use { p -> p.text().use { it.string() } }
            val expectedPixels = doc.loadPage(0).use { it.render(200).pixels }
            val shared = doc.loadPage(0)
            val errors = AtomicInteger()
            val start = CountDownLatch(1)
            val workers = (0 until 8).map { t ->
                thread {
                    start.await()
                    try {
                        repeat(10) { i ->
                            when ((t + i) % 5) {
                                0 -> doc.loadPage(i % 3).use { it.render(120) }
                                1 -> if (!shared.render(200, options = RenderOptions(threads = 2)).pixels.contentEquals(expectedPixels))
                                    errors.incrementAndGet()
                                2 -> if (doc.search("widget").size != 3) errors.incrementAndGet()
                                3 -> doc.loadPage(0).use { p -> p.text().use { if (it.string() != expectedText) errors.incrementAndGet() } }
                                else -> if (doc.callTool("page_text", "{\"page\":${i % 3 + 1}}").isError) errors.incrementAndGet()
                            }
                        }
                    } catch (e: Throwable) {
                        System.err.println("thread $t: $e")
                        errors.incrementAndGet()
                    }
                }
            }
            start.countDown()
            workers.forEach { it.join() }
            shared.close()
            check(errors.get() == 0, "concurrent calls on one document: ${errors.get()} errors")
        }

        // Closing while other threads use the document: their calls finish or throw IllegalStateException.
        val doc = ctx.open(bytes)
        val unexpected = AtomicInteger()
        val running = CountDownLatch(4)
        val workers = (0 until 4).map {
            thread {
                running.countDown()
                try {
                    while (true) {
                        doc.search("gears")
                        doc.loadPage(1).use { it.render(50) }
                    }
                } catch (_: IllegalStateException) {
                } catch (e: Throwable) {
                    System.err.println("unexpected: $e")
                    unexpected.incrementAndGet()
                }
            }
        }
        running.await()
        Thread.sleep(50)
        doc.close()
        workers.forEach { it.join() }
        check(unexpected.get() == 0 && doc.isClosed, "close while in use")
    }
}

// ---- views -------------------------------------------------------------------------------------------------

// Four pages filled red, green, blue and grey.
private fun viewPdf(): ByteArray = pages(
    listOf("1 0 0 rg", "0 1 0 rg", "0 0 1 rg", "0.5 g").map { "$it 0 0 600 800 re f" },
    "",
)

// The pages in one column, 20 units apart.
private val viewColumn = DoubleArray(16) { i -> if (i % 4 == 1) (i / 4) * 820.0 else doubleArrayOf(0.0, 0.0, 600.0, 800.0)[i % 4] }

// What an app does each frame: takes the ready tiles with their pixels, drops the evicted ones, reads the list.
private class ViewApp {
    lateinit var view: View
    val tiles = HashMap<Long, ViewTile>()
    val held = HashMap<Long, ByteBuffer>()
    var drewUnknown = false
    var badPixels = 0
    var evicted = 0
    val wakes = AtomicInteger()
    private val woken = Semaphore(0)
    val listener = WakeListener {
        wakes.incrementAndGet()
        woken.release()
    }

    fun pump(): ViewDrawList {
        while (true) {
            val ready = view.takeReady(8)
            if (ready.isEmpty()) break
            for (t in ready) {
                val px = view.pixels(t)
                if (px != null && px.capacity() == t.pixelWidth * t.pixelHeight * 4) held[t.id] = px else ++badPixels
                tiles[t.id] = t
            }
        }
        for (id in view.takeEvicted()) {
            held.remove(id)
            tiles.remove(id)
            ++evicted
        }
        val list = view.drawList()
        if (list.items.any { it.id !in held }) drewUnknown = true
        return list
    }

    // Frames until nothing is waiting (or a time limit).
    fun settle(): ViewDrawList {
        val end = System.nanoTime() + 20_000_000_000L
        while (true) {
            val list = pump()
            if (!list.busy || System.nanoTime() > end) return list
            woken.tryAcquire(20, TimeUnit.MILLISECONDS)
        }
    }

    // The pixel (0xRRGGBBAA) at the centre of the topmost sharp tile of page in list; null when there is none.
    fun centre(page: Int, list: ViewDrawList): Int? {
        val d = list.items.lastOrNull { tiles[it.id]?.let { t -> t.page == page && !t.isPreview } == true } ?: return null
        val t = tiles.getValue(d.id)
        val px = held.getValue(d.id)
        val at = ((t.pixelHeight / 2) * t.pixelWidth + t.pixelWidth / 2) * 4
        return ((px.get(at).toInt() and 0xFF) shl 24) or ((px.get(at + 1).toInt() and 0xFF) shl 16) or
            ((px.get(at + 2).toInt() and 0xFF) shl 8) or (px.get(at + 3).toInt() and 0xFF)
    }
}

// An opaque grey near 50 % as 0xRRGGBBAA.
private fun midGrey(rgba: Int?) = rgba != null && (rgba and 0xFF) == 0xFF &&
    listOf(24, 16, 8).map { (rgba ushr it) and 0xFF }.let { c -> c.distinct().size == 1 && c[0] in 0x7E..0x81 }

private val viewOptions = ViewOptions(threads = 2, tileSize = 128, memoryBudget = 64L shl 20, previewSize = 64)

private fun testView(ctx: Context) {
    val doc = ctx.open(viewPdf())
    expectStatus(Status.ARGUMENT, "view tile size out of range") { doc.createView(ViewOptions(tileSize = 8)) }
    val layers = doc.layers()
    val app = ViewApp()
    app.view = doc.createView(viewOptions, app.listener)
    doc.close() // the view keeps the document open
    val view = app.view
    expectThrows<IllegalArgumentException>("layout of 3 values") { view.setLayout(DoubleArray(3)) }
    view.setLayout(viewColumn)
    view.setCrops(emptyList())
    view.setRender(RenderOptions(layers = layers))
    layers.close() // kept open while the view uses it
    view.update(Viewport(0.0, 0.0, 600.0, 1000.0, scale = 0.5))
    var list = app.settle()
    check(list.complete && !list.busy, "view settles to complete")
    check(list.items.isNotEmpty() && !app.drewUnknown && app.badPixels == 0, "draw list of taken tiles: ${list.items.size}")
    check(app.wakes.get() > 0, "wake listener called")
    check(app.centre(0, list) == 0xFF0000FF.toInt(), "red first page: ${app.centre(0, list)?.let { "%08x".format(it) }}")
    check(app.centre(1, list) == 0x00FF00FF, "green second page")
    check(app.centre(3, list) == null, "fourth page not on screen")
    check(app.tiles.values.any { it.isPreview && it.level == View.PREVIEW_LEVEL }, "previews taken")
    check(app.tiles.values.all { it.format == PixelFormat.RGBA_PREMULTIPLIED && it.stride >= it.pixelWidth * 4 }, "tile format")

    val stats = view.stats
    check(stats.rendered > 0 && stats.tiles > 0 && stats.previews > 0 && stats.bytes > 0, "view stats counts: $stats")
    check(stats.budget == 64L shl 20 && stats.pixelBytes == 0L, "view stats memory")
    check(stats.updates == 1L && stats.queuedByPriority.size == 4 && stats.queuedByPriority.all { it >= 0 }, "view stats queue")
    check(stats.renderMs >= 0 && stats.renderMsMax >= stats.renderMsP95 && stats.screenWanted >= stats.screenPresent, "view stats times")
    check(stats.diskUsage == 0L && stats.fromDisk == 0L, "no disk cache")
    val sharp = list.items.mapNotNull { app.tiles[it.id] }.filter { !it.isPreview }
    check(sharp.any { it.level == stats.level }, "sharp tiles at the stats level ${stats.level}")

    val infos = view.tileInfos()
    check(infos.size >= stats.tiles + stats.previews && infos.any { it.state == TileState.DRAWABLE }, "tile infos: ${infos.size}")
    check(infos.all { it.page in 0..3 && it.width > 0 && it.height > 0 && it.priority in -1..3 }, "tile info values")
    check(infos.filter { it.state == TileState.DRAWABLE }.all { it.ms >= 0 && !it.fromDisk }, "drawable tile infos")

    // Pixels: copied into a buffer of the caller, kept, then freed.
    view.update(Viewport(0.0, 1640.0, 600.0, 1000.0, scale = 0.5, vy = 100.0, moving = true))
    view.update(Viewport(0.0, 1640.0, 600.0, 1000.0, scale = 0.5))
    var copied = 0
    val end = System.nanoTime() + 20_000_000_000L
    while (copied == 0 && System.nanoTime() < end) {
        for (t in view.takeReady()) {
            app.tiles[t.id] = t
            if (copied++ > 0) {
                view.pixels(t)?.let { app.held[t.id] = it }
                continue
            }
            val stride = t.pixelWidth * 4 + 16
            val buffer = ByteBuffer.allocateDirect(stride * t.pixelHeight)
            expectStatus(Status.ARGUMENT, "copy into a small buffer") { view.copyPixels(t, ByteBuffer.allocateDirect(4), free = false) }
            check(view.copyPixels(t, buffer, stride, free = false), "copy pixels, kept")
            val again = view.pixels(t)
            check(again != null && (0 until t.pixelHeight).all { y ->
                (0 until t.pixelWidth * 4).all { x -> buffer.get(y * stride + x) == again.get(y * t.pixelWidth * 4 + x) }
            }, "copied pixels agree")
            check(!view.copyPixels(t, buffer), "pixels gone once freed")
            check(view.pixels(t) == null, "no pixels once freed")
            expectThrows<IllegalArgumentException>("copy into a heap buffer") {
                view.copyPixels(t, ByteBuffer.allocate(stride * t.pixelHeight))
            }
            if (again != null) app.held[t.id] = again
        }
        Thread.sleep(5)
    }
    check(copied > 0, "tiles of the new viewport")
    list = app.settle()
    check(list.complete && midGrey(app.centre(3, list)), "grey fourth page")

    // A change of how pages look evicts every tile.
    val before = app.evicted
    view.setRender(RenderOptions(levels = 2))
    list = app.settle()
    check(app.evicted > before, "tiles evicted by a render change")
    val grey = app.centre(3, list)
    check(list.complete && grey != null && !midGrey(grey), "two levels of grey")
    check(!app.drewUnknown, "evicted tiles not drawn")

    view.close()
    view.close()
    expectThrows<IllegalStateException>("view closed") { view.drawList() }

    // The listener may close the view from a render thread.
    ctx.open(viewPdf()).use { d ->
        val closed = CountDownLatch(1)
        lateinit var v: View
        v = d.createView(viewOptions) {
            v.close()
            closed.countDown()
        }
        v.setLayout(viewColumn)
        v.update(Viewport(0.0, 0.0, 600.0, 800.0))
        check(closed.await(20, TimeUnit.SECONDS) && v.isClosed, "view closed by its listener")
    }
}

private fun testViewerPrefs(ctx: Context, doc: Document) {
    check(doc.viewerPrefs == ViewerPrefs(false, PageLayout.UNSET, PageMode.UNSET, false, false, false, false, false),
        "no viewer preferences: ${doc.viewerPrefs}")
    val bytes = pages(
        listOf(""), "",
        catalog = "/PageLayout /TwoPageRight /PageMode /UseOutlines /ViewerPreferences << /Direction /R2L " +
            "/DisplayDocTitle true /FitWindow true /HideMenubar true >>",
    )
    ctx.open(bytes).use {
        check(it.viewerPrefs == ViewerPrefs(true, PageLayout.TWO_PAGE_RIGHT, PageMode.OUTLINES, true, true, false, true, false),
            "viewer preferences: ${it.viewerPrefs}")
    }
}

private fun testFileState(ctx: Context, dir: File) {
    val bytes = viewPdf()
    ctx.open(bytes).use { check(it.fileState == FileState.UNKNOWN, "file state of a document in memory") }
    val file = File(dir, "kotlin-file-state.pdf")
    file.writeBytes(bytes)
    ctx.open(file.path).use { doc ->
        check(doc.fileState == FileState.UNCHANGED, "file state unchanged")
        if (System.getProperty("os.name").orEmpty().startsWith("Windows")) return@use
        file.appendBytes(latin1("% more\n"))
        check(doc.fileState == FileState.CHANGED, "file state after an append: ${doc.fileState}")
        file.delete()
        check(doc.fileState == FileState.MISSING, "file state after deletion: ${doc.fileState}")
    }
    file.delete()
}

// The pixel at page point (x, y) of a 600 x 800 page drawn 60 pixels wide, as 0xAARRGGBB.
private fun editPixel(doc: Document, index: Int, x: Int, y: Int): Int =
    doc.loadPage(index).use { it.render(60).argb()[(800 - y) / 10 * 60 + x / 10] }

private fun reddish(p: Int) = (p shr 16 and 0xFF) > 200 && (p shr 8 and 0xFF) < 80 && (p and 0xFF) < 80

private fun bluish(p: Int) = (p shr 16 and 0xFF) < 80 && (p and 0xFF) > 200

private fun white(p: Int) = p == 0xFFFFFFFF.toInt()

private fun annotsOf(doc: Document, index: Int) = doc.loadPage(index).use { it.annotations() }

private fun testEditing(ctx: Context, dir: File) {
    val original = pages(listOf("", ""), "")
    val file = File(dir, "kotlin-edit.pdf")
    file.writeBytes(original)
    val line = InkStroke(floatArrayOf(100f, 400f, 300f, 400f, 500f, 400f))
    val red = InkStyle(Rgb(1f, 0f, 0f), width = 40f)
    val id: String
    ctx.open(file.path).use { doc ->
        check(!doc.isDirty && white(editPixel(doc, 0, 300, 400)), "unedited document")
        val g0 = doc.generation
        val pg1 = doc.pageGeneration(1)
        val before = doc.loadPage(0)
        val fingerprint = doc.fingerprint
        id = doc.addInk(0, listOf(line), red)
        check(id.startsWith("lp-") && id.length == 19, "ink id $id")
        check(doc.isDirty, "dirty after an edit")
        check(doc.generation > g0, "document generation after an edit")
        check(doc.pageGeneration(0) > 0 && doc.pageGeneration(0) != before.generation, "page generation after an edit")
        check(doc.pageGeneration(1) == pg1, "generation of another page")
        check(before.annotations().isEmpty(), "a page loaded before the edit is unchanged")
        before.close()
        doc.loadPage(0).use { check(it.generation == doc.pageGeneration(0), "generation of a page loaded again") }
        val list = annotsOf(doc, 0)
        check(list.size == 1 && list[0].type == "Ink" && list[0].name == id && list[0].color == Rgb(1f, 0f, 0f),
            "ink annotation $list")
        check(reddish(editPixel(doc, 0, 300, 400)), "ink drawn")
        check(white(editPixel(doc, 0, 300, 600)) && white(editPixel(doc, 1, 300, 400)), "ink only where drawn")

        // Saved in place: the old bytes stay, the update is appended.
        val g1 = doc.generation
        doc.save(file.path)
        check(!doc.isDirty && doc.generation > g1, "clean after saving")
        check(doc.fileState == FileState.UNCHANGED, "file state after saving: ${doc.fileState}")
        check(doc.fingerprint != fingerprint, "fingerprint after saving")
        val after = file.readBytes()
        check(after.size > original.size && after.copyOf(original.size).contentEquals(original), "saved in place")
        ctx.open(file.path).use { again ->
            check(annotsOf(again, 0).map { it.name } == listOf(id), "ink annotation after reopening")
            check(reddish(editPixel(again, 0, 300, 400)), "ink drawn after reopening")
        }

        // Restyled: the same id, blue now.
        doc.setInkStyle(0, id, red.copy(color = Rgb(0f, 0f, 1f)))
        check(bluish(editPixel(doc, 0, 300, 400)), "ink restyled")
        check(annotsOf(doc, 0).map { it.name } == listOf(id), "restyled ink keeps its id")
        expectStatus(Status.ARGUMENT, "restyle of an unknown id") { doc.setInkStyle(0, "lp-none", red) }

        // Removed, and saved whole to another file.
        doc.deleteAnnotation(0, id)
        check(annotsOf(doc, 0).isEmpty() && white(editPixel(doc, 0, 300, 400)), "ink removed")
        expectStatus(Status.ARGUMENT, "removal of an unknown id") { doc.deleteAnnotation(0, id) }
        val copy = File(dir, "kotlin-edit-copy.pdf")
        copy.delete()
        doc.save(copy.path)
        check(file.readBytes().contentEquals(after), "the first file is left as it was")
        ctx.open(copy.path).use { again ->
            check(annotsOf(again, 0).isEmpty() && white(editPixel(again, 0, 300, 400)), "removal saved")
        }
        copy.delete()

        // Pressure and a highlighter, several strokes.
        val pen = InkStroke(floatArrayOf(100f, 200f, 500f, 200f), floatArrayOf(10f, 60f))
        val marker = InkStyle(Rgb(1f, 1f, 0f), width = 50f, opacity = 0.5f, blend = InkBlend.MULTIPLY)
        val two = doc.addInk(1, listOf(pen, line), marker)
        check(two != id && annotsOf(doc, 1).map { it.name } == listOf(two), "second ink annotation")
        val over = editPixel(doc, 1, 300, 400)
        check((over shr 16 and 0xFF) == 255 && (over shr 8 and 0xFF) == 255 && (over and 0xFF) in 100..150,
            "highlighter over white: ${"%08x".format(over)}")

        // Bad input.
        expectThrows<IllegalArgumentException>("stroke of an odd number of values") { InkStroke(floatArrayOf(1f)) }
        expectThrows<IllegalArgumentException>("stroke without points") { InkStroke(FloatArray(0)) }
        expectThrows<IllegalArgumentException>("widths not one per point") {
            InkStroke(floatArrayOf(1f, 2f, 3f, 4f), floatArrayOf(1f))
        }
        expectStatus(Status.ARGUMENT, "no strokes") { doc.addInk(0, emptyList()) }
        expectStatus(Status.ARGUMENT, "width 0") { doc.addInk(0, listOf(line), InkStyle(width = 0f)) }
        expectStatus(Status.ARGUMENT, "point not finite") { doc.addInk(0, listOf(InkStroke(floatArrayOf(0f, Float.NaN)))) }
        expectStatus(Status.ARGUMENT, "page out of range") { doc.addInk(2, listOf(line)) }
        expectStatus(Status.ARGUMENT, "bad descriptor") { doc.saveFd(-1) }
        expectThrows<IllegalArgumentException>("NUL in an id") { doc.deleteAnnotation(0, "a\u0000b") }
    }

    // Saved through a descriptor.
    if (!System.getProperty("os.name").orEmpty().startsWith("Windows")) {
        file.writeBytes(original)
        RandomAccessFile(file, "rw").use { raf ->
            val fd = descriptorOf(raf.fd)
            check(fd != null, "file descriptor accessible")
            if (fd != null) {
                ctx.openFd(fd).use { doc ->
                    doc.addInk(0, listOf(line), red)
                    doc.saveFd(fd, append = true)
                    check(!doc.isDirty, "clean after saving to a descriptor")
                }
            }
        }
        val after = file.readBytes()
        check(after.size > original.size && after.copyOf(original.size).contentEquals(original), "appended to a descriptor")
        ctx.open(after).use { check(reddish(editPixel(it, 0, 300, 400)), "ink saved through a descriptor") }
    }
    file.delete()

    // An encrypted document whose permissions do not allow annotations takes none with the user password.
    ctx.open(encryptedPdf(), "secret").use { doc ->
        val g = doc.generation
        expectStatus(Status.READ_ONLY, "ink without the permission") { doc.addInk(0, listOf(line)) }
        expectStatus(Status.READ_ONLY, "removal without the permission") { doc.deleteAnnotation(0, "x") }
        check(!doc.isDirty && doc.generation == g, "encrypted document unchanged")
    }
    // With the owner password it does.
    ctx.open(encryptedPdf(), "owner").use { doc ->
        doc.addInk(0, listOf(line))
        check(doc.isDirty && annotsOf(doc, 0).size == 1, "ink with the owner password")
    }
}

private fun testCleanScan(ctx: Context, dir: File) {
    ctx.open(looksPdf()).use { doc ->
        doc.loadPage(0).use { page ->
            check(page.scanSkew == 0.0, "scan skew of a vector page")
            val clean = looksRow(page, RenderOptions(looks = setOf(Look.CLEAN_SCAN)))
            check(clean.contentEquals(looksRow(page, RenderOptions())), "clean look leaves a vector page as it is")
        }
    }
    val out = File(dir, "kotlin-clean.pdf")
    out.delete()
    ctx.open(samplePdf()).use { doc ->
        doc.saveCleanScans(out.path)
        ctx.open(out.path).use { check(it.pageCount == doc.pageCount, "clean scans: page count") }
        expectStatus(Status.ARGUMENT, "clean scans: resolution too high") { doc.saveCleanScans(out.path, 100.0) }
    }
    out.delete()
}

private fun testSaveCopy(ctx: Context, dir: File) {
    val line = InkStroke(floatArrayOf(100f, 400f, 300f, 400f, 500f, 400f))
    val red = InkStyle(Rgb(1f, 0f, 0f), width = 40f)
    val file = File(dir, "kotlin-copy-src.pdf")
    val copy = File(dir, "kotlin-copy.pdf")
    val original = pages(listOf("", ""), "")
    file.writeBytes(original)
    copy.delete()

    // A copy has the edits; the document still stands for its file, edits unsaved.
    ctx.open(file.path).use { doc ->
        val id = doc.addInk(0, listOf(line), red)
        doc.saveCopy(copy.path)
        check(doc.isDirty, "dirty after saving a copy")
        check(file.readBytes().contentEquals(original), "original file untouched by a copy")
        ctx.open(copy.path).use { again ->
            check(annotsOf(again, 0).map { it.name } == listOf(id), "ink in the copy")
            check(reddish(editPixel(again, 0, 300, 400)), "ink drawn in the copy")
        }
        expectStatus(Status.IO, "copy to a missing directory") {
            doc.saveCopy(File(File(dir, "no-such-dir"), "x.pdf").path)
        }
        expectThrows<IllegalArgumentException>("NUL in a copy path") { doc.saveCopy("a\u0000b.pdf") }
    }
    copy.delete()
    file.delete()

    // An encrypted copy keeps its passwords, unless decrypted.
    val plain = File(dir, "kotlin-copy-plain.pdf")
    plain.delete()
    ctx.open(encryptedPdf(), "owner").use { doc ->
        val id = doc.addInk(0, listOf(line), red)
        doc.saveCopy(copy.path)
        doc.saveCopy(plain.path, decrypt = true)
        expectStatus(Status.PASSWORD, "encrypted copy without a password") { ctx.open(copy.path) }
        ctx.open(copy.path, "secret").use { again ->
            check(again.info.encrypted && again.info.permissions == -44, "encrypted copy info ${again.info}")
            check(annotsOf(again, 0).map { it.name } == listOf(id), "ink in the encrypted copy")
            again.loadPage(0).use { page ->
                page.text().use { check(it.string().contains("Confidential widget"), "text of the encrypted copy") }
            }
        }
        ctx.open(plain.path).use { again ->
            check(!again.info.encrypted, "decrypted copy info ${again.info}")
            check(annotsOf(again, 0).map { it.name } == listOf(id), "ink in the decrypted copy")
            again.loadPage(0).use { page ->
                page.text().use { check(it.string().contains("Confidential widget"), "text of the decrypted copy") }
            }
        }
    }
    copy.delete()
    plain.delete()
}

private fun near(a: Double, b: Double) = kotlin.math.abs(a - b) < 0.01

private fun testErasers(ctx: Context) {
    ctx.open(pages(listOf(""), "")).use { doc ->
        val red = InkStyle(Rgb(1f, 0f, 0f), width = 2f)
        val id = doc.addInk(0, listOf(InkStroke(floatArrayOf(100f, 400f, 300f, 400f))), red)
        val r0 = annotsOf(doc, 0)[0]
        check(doc.erase(0, floatArrayOf(200f, 350f, 200f, 450f), EraseMode.AREA) == 1, "area erase changes the ink")
        val cut = annotsOf(doc, 0)
        check(cut.size == 1 && cut[0].name == id, "ink kept: $cut")
        check(Math.abs(cut[0].x0 - r0.x0) < 0.5 && Math.abs(cut[0].x1 - r0.x1) < 0.5, "ink spans both ends: $cut")
        check(doc.erase(0, floatArrayOf(90f, 400f, 310f, 400f)) == 1 && annotsOf(doc, 0).isEmpty(), "stroke erase")
        doc.undo()
        check(annotsOf(doc, 0).size == 1, "erase undone")
        check(doc.erase(0, floatArrayOf(10f, 790f)) == 0, "far tap erases nothing")
        check(doc.erase(0, floatArrayOf(90f, 400f, 310f, 400f), highlightersOnly = true) == 0, "pen is not a highlighter")
        expectStatus(Status.ARGUMENT, "eraser radius 0") { doc.erase(0, floatArrayOf(200f, 400f), radius = 0.0) }
    }
    check(InkStroke.isScribble(FloatArray(20) { if (it % 2 == 0) (it / 2 % 2 * 40).toFloat() else (it / 2).toFloat() }),
        "zigzag is a scribble")
    check(!InkStroke.isScribble(floatArrayOf(0f, 0f, 40f, 0f)), "a line is not a scribble")
}

private fun testInkSnap(ctx: Context) {
    // every character 10 units wide: "brave" spans x 70 to 120
    val font = "/F1 << /Type /Font /Subtype /Type1 /BaseFont /Helvetica /FirstChar 32 /LastChar 126 /Widths [" +
        List(95) { "500" }.joinToString(" ") + "] >>"
    val stroke = FloatArray(48) { if (it % 2 == 0) 72f + it else 78f + (if (it / 2 % 2 == 0) 0.4f else -0.4f) }
    ctx.open(pages(listOf("BT /F1 20 Tf 10 80 Td (Hello brave world) Tj ET"), "/Font << $font >>")).use { doc ->
        val snap: InkSnap
        doc.loadPage(0).use { page ->
            page.text().use { text ->
                val s = text.snapInk(stroke)
                check(s?.kind == MarkupKind.UNDERLINE && s.quads.size == 1, "stroke under a word: $s")
                snap = s!!
                check(text.string(snap.first, snap.count) == "brave", "snapped to: ${text.string(snap.first, snap.count)}")
                check(text.snapInk(floatArrayOf(200f, 400f, 260f, 400f)) == null, "stroke far from text")
            }
            check(page.snapInkToImageText(floatArrayOf(200f, 400f, 260f, 400f)) == null, "no image text to snap to")
        }
        val ink = doc.addInk(0, listOf(InkStroke(stroke)), InkStyle(Rgb(1f, 0f, 0f), width = 1f))
        val id = doc.snapInk(0, ink, snap)
        val a = annotsOf(doc, 0)
        check(a.size == 1 && a[0].type == "Underline" && a[0].name == id && a[0].snapped, "snapped markup: $a")
        check(doc.unsnapInk(0, id) == ink, "unsnapped to the ink")
        val b = annotsOf(doc, 0)
        check(b.size == 1 && b[0].type == "Ink" && !b[0].snapped, "ink back: $b")
        expectStatus(Status.ARGUMENT, "unsnap of ink") { doc.unsnapInk(0, ink) }
    }
}

private fun testInkText(ctx: Context) {
    ctx.open(pages(listOf(""), "")).use { doc ->
        val id = doc.addInk(0, listOf(InkStroke(floatArrayOf(100f, 400f, 300f, 400f))))
        fun quad(x: Double) = Quad(x, 410.0, x + 50, 410.0, x, 390.0, x + 50, 390.0)
        doc.setInkText(0, id, listOf(InkWord("Café", quad(100.0)), InkWord("con", quad(160.0)),
            InkWord("leche", quad(220.0))))
        val a = annotsOf(doc, 0)[0]
        check(a.contents == "Café con leche", "ink text is the comment: ${a.contents}")
        check(a.inkWords.size == 3 && a.inkWords[2] == InkWord("leche", quad(220.0)), "ink words: ${a.inkWords}")
        doc.loadPage(0).use { page ->
            val found = page.findInInk("cafe con")
            check(found.size == 1 && found[0].annotation == 0 && found[0].firstWord == 0 && found[0].wordCount == 2,
                "found in ink: $found")
            check(page.findInInk("cafe", SearchOptions(matchDiacritics = true)).isEmpty(), "diacritics kept apart")
        }
        doc.setInkText(0, id, emptyList())
        check(doc.loadPage(0).use { it.findInInk("cafe con") }.isEmpty(), "ink text cleared")
        val sq = doc.addMarkup(0, Markup(MarkupKind.SQUARE, x0 = 100.0, y0 = 100.0, x1 = 200.0, y1 = 150.0))
        expectStatus(Status.ARGUMENT, "ink text on a square") { doc.setInkText(0, sq, listOf(InkWord("x", quad(100.0)))) }
    }
}

private fun testInkShapes(ctx: Context) {
    val line = InkShape.fit(listOf(InkStroke(floatArrayOf(10f, 10f, 50f, 30f, 90f, 50f))))
    check(line?.kind == InkShapeKind.LINE && line.points.size == 4, "straight stroke is a line: $line")

    val corners = arrayOf(floatArrayOf(20f, 20f), floatArrayOf(80f, 20f), floatArrayOf(80f, 60f), floatArrayOf(20f, 60f))
    val xy = ArrayList<Float>()
    for (c in 0 until 4) {
        val a = corners[c]
        val b = corners[(c + 1) % 4]
        for (i in 0 until 20) {
            val t = i / 20f
            val w = if (i % 2 == 0) 0.75f else -0.75f
            xy += a[0] + (b[0] - a[0]) * t + (if (a[1] == b[1]) 0f else w)
            xy += a[1] + (b[1] - a[1]) * t + (if (a[1] == b[1]) w else 0f)
        }
    }
    xy += 20f
    xy += 20f
    val rect = InkShape.fit(listOf(InkStroke(xy.toFloatArray())))
    check(rect?.kind == InkShapeKind.RECTANGLE && rect.level, "wobbly box is a level rectangle: $rect")
    val box = rect!!.box
    check(Math.abs(box.x0 - 20) < 3 && Math.abs(box.y0 - 20) < 3 && Math.abs(box.x1 - 80) < 3 &&
        Math.abs(box.y1 - 60) < 3, "rectangle box: $box")
    ctx.open(pages(listOf(""), "")).use { doc ->
        val id = doc.addShape(0, rect, Rgb(0f, 0f, 1f), 2f)
        val list = annotsOf(doc, 0)
        check(list.size == 1 && list[0].name == id && list[0].type == "Square", "shape stored as a square: $list")
    }

    var seed = 12345
    val scrawl = FloatArray(80) {
        seed = seed * 1103515245 + 12345
        ((seed ushr 16) % 100).toFloat()
    }
    check(InkShape.fit(listOf(InkStroke(scrawl))) == null, "scrawl fits nothing")
    expectStatus(Status.ARGUMENT, "no strokes to fit") { InkShape.fit(emptyList()) }
}

private fun testAnnotationGeometry(ctx: Context) {
    ctx.open(pages(listOf(""), "")).use { doc ->
        val id = doc.addInk(0, listOf(InkStroke(floatArrayOf(100f, 400f, 300f, 400f, 500f, 400f))),
            InkStyle(Rgb(1f, 0f, 0f), width = 4f))
        doc.loadPage(0).use { page ->
            check(page.lassoAnnotations(doubleArrayOf(50.0, 350.0, 550.0, 350.0, 550.0, 450.0, 50.0, 450.0)) == listOf(0),
                "lasso around the ink")
            check(page.lassoAnnotations(doubleArrayOf(0.0, 0.0, 10.0, 0.0, 10.0, 10.0)).isEmpty(), "lasso far away")
        }
        val r0 = annotsOf(doc, 0)[0]
        doc.transformAnnotations(0, listOf(id), doubleArrayOf(1.0, 0.0, 0.0, 1.0, 5.0, -10.0))
        val r1 = annotsOf(doc, 0)[0]
        check(Math.abs(r1.x0 - r0.x0 - 5) < 0.01 && Math.abs(r1.y0 - r0.y0 + 10) < 0.01 &&
            Math.abs(r1.x1 - r0.x1 - 5) < 0.01 && Math.abs(r1.y1 - r0.y1 + 10) < 0.01, "moved: $r1 from $r0")
        doc.undo()
        check(annotsOf(doc, 0)[0].let { it.x0 == r0.x0 && it.y1 == r0.y1 }, "move undone")
        doc.restyleAnnotations(0, listOf(id), color = Rgb(0f, 0f, 1f), width = 8f)
        val r2 = annotsOf(doc, 0)[0]
        check(r2.color == Rgb(0f, 0f, 1f) && r2.y1 - r2.y0 > r0.y1 - r0.y0, "restyled: $r2")
        expectStatus(Status.ARGUMENT, "restyle nothing") { doc.restyleAnnotations(0, listOf(id)) }
        val line = doc.addMarkup(0, Markup.of(MarkupKind.LINE).copy(points = floatArrayOf(10f, 10f, 90f, 90f)))
        expectStatus(Status.UNSUPPORTED, "restyle a line") { doc.restyleAnnotations(0, listOf(id, line), opacity = 0.5f) }
    }
    ctx.open(samplePdf()).use { doc ->
        doc.loadPage(0).use { page ->
            val b = page.box
            val runs = page.text().use { it.lasso(doubleArrayOf(b.x0, b.y0, b.x1, b.y0, b.x1, b.y1, b.x0, b.y1)) }
            check(runs.isNotEmpty(), "text lasso over the page")
        }
    }
}

private fun testMarkup(ctx: Context) {
    // Defaults per kind.
    check(Markup.of(MarkupKind.HIGHLIGHT).color == Rgb(1f, 0.9f, 0.2f) && Markup.of(MarkupKind.HIGHLIGHT).width == 1f,
        "highlight defaults")
    check(Markup.of(MarkupKind.FREE_TEXT).width == 0f && Markup.of(MarkupKind.FREE_TEXT).color == Rgb(0f, 0f, 0f),
        "free text defaults")
    check(Markup.of(MarkupKind.STAMP).text == "Approved" && Markup.of(MarkupKind.STAMP).width == 2f, "stamp defaults")
    check(Markup.of(MarkupKind.LINE).fontSize == 12f && Markup.of(MarkupKind.LINE).fill == null, "line defaults")
    check(Markup(MarkupKind.LINE, points = floatArrayOf(1f, 2f, 3f, 4f)) ==
        Markup(MarkupKind.LINE, points = floatArrayOf(1f, 2f, 3f, 4f)), "markup equality")
    expectThrows<IllegalArgumentException>("points of an odd number of values") {
        Markup(MarkupKind.LINE, points = floatArrayOf(1f))
    }

    ctx.open(pages(listOf("", ""), "")).use { doc ->
        val quad = Quad(100.0, 600.0, 300.0, 600.0, 300.0, 620.0, 100.0, 620.0)
        val comment = "Nota: \u00f1and\u00fa \u2713 \u65e5\u672c"
        val hl = doc.addMarkup(0, Markup(MarkupKind.HIGHLIGHT, quads = listOf(quad), contents = comment, author = "Ana"))
        check(hl.startsWith("lp-") && doc.isDirty, "highlight id $hl")
        val h = annotsOf(doc, 0).singleOrNull()
        check(h != null && h.type == "Highlight" && h.name == hl && h.contents == comment && h.author == "Ana",
            "highlight read back: $h")
        val q = h?.quads?.singleOrNull()
        check(q != null && near(q.x0, 100.0) && near(q.y0, 600.0) && near(q.x2, 300.0) && near(q.y2, 620.0),
            "highlight quad: $q")
        val over = editPixel(doc, 0, 200, 610)
        check((over shr 16 and 0xFF) > 200 && (over and 0xFF) < 120, "highlight drawn: ${"%08x".format(over)}")

        val note = doc.addMarkup(0, Markup(MarkupKind.NOTE, points = floatArrayOf(50f, 750f), contents = "Revisar"))
        val ft = doc.addMarkup(0, Markup(MarkupKind.FREE_TEXT, x0 = 100.0, y0 = 300.0, x1 = 400.0, y1 = 360.0,
            text = "Hola", fill = Rgb(0.85f, 0.9f, 1f)))
        var list = annotsOf(doc, 0)
        check(list.firstOrNull { it.name == note }?.let { it.type == "Text" && it.contents == "Revisar" } == true,
            "note read back: $list")
        check(list.firstOrNull { it.name == ft }?.let { it.type == "FreeText" && it.contents == "Hola" } == true,
            "free text read back: $list")

        // Comments changed: free text shows its comment.
        doc.setAnnotationContents(0, ft, "Adi\u00f3s")
        doc.setAnnotationContents(0, hl, null)
        list = annotsOf(doc, 0)
        check(list.firstOrNull { it.name == ft }?.contents == "Adi\u00f3s", "free text contents changed: $list")
        check(list.firstOrNull { it.name == hl }?.contents == "", "highlight contents removed: $list")

        // Changed in place: same kind, same id.
        doc.setMarkup(0, ft, Markup(MarkupKind.FREE_TEXT, x0 = 100.0, y0 = 300.0, x1 = 400.0, y1 = 360.0,
            text = "Otra", fontSize = 18f))
        list = annotsOf(doc, 0)
        check(list.size == 3 && list.firstOrNull { it.name == ft }?.contents == "Otra", "free text changed: $list")

        // The other kinds.
        val others = listOf(
            Markup(MarkupKind.UNDERLINE, quads = listOf(quad)),
            Markup(MarkupKind.STRIKE_OUT, quads = listOf(quad)),
            Markup(MarkupKind.SQUIGGLY, quads = listOf(quad)),
            Markup(MarkupKind.LINE, points = floatArrayOf(100f, 200f, 300f, 200f), width = 2f,
                lineEnd = LineEnding.CLOSED_ARROW),
            Markup(MarkupKind.SQUARE, x0 = 100.0, y0 = 100.0, x1 = 200.0, y1 = 150.0, fill = Rgb(0f, 0.8f, 0f)),
            Markup(MarkupKind.CIRCLE, x0 = 300.0, y0 = 100.0, x1 = 400.0, y1 = 150.0),
            Markup(MarkupKind.POLYGON, points = floatArrayOf(450f, 100f, 550f, 100f, 500f, 180f)),
            Markup(MarkupKind.POLYLINE, points = floatArrayOf(450f, 200f, 500f, 250f, 550f, 200f),
                lineStart = LineEnding.OPEN_ARROW),
            Markup(MarkupKind.STAMP, x0 = 400.0, y0 = 700.0, x1 = 550.0, y1 = 760.0),
        )
        val ids = others.map { doc.addMarkup(1, it) }
        check(annotsOf(doc, 1).map { it.type } ==
            listOf("Underline", "StrikeOut", "Squiggly", "Line", "Square", "Circle", "Polygon", "PolyLine", "Stamp") &&
            annotsOf(doc, 1).map { it.name } == ids, "every kind added: ${annotsOf(doc, 1)}")

        // Bad input.
        expectStatus(Status.ARGUMENT, "markup of another kind") {
            doc.setMarkup(0, hl, Markup(MarkupKind.SQUARE, x0 = 100.0, y0 = 100.0, x1 = 200.0, y1 = 150.0))
        }
        expectStatus(Status.ARGUMENT, "highlight without quads") { doc.addMarkup(0, Markup.of(MarkupKind.HIGHLIGHT)) }
        expectStatus(Status.ARGUMENT, "markup of an unknown id") { doc.setMarkup(0, "lp-none", Markup.of(MarkupKind.NOTE)) }
        expectStatus(Status.ARGUMENT, "contents of an unknown id") { doc.setAnnotationContents(0, "lp-none", "x") }
        expectStatus(Status.ARGUMENT, "opacity not finite") {
            doc.addMarkup(0, Markup(MarkupKind.HIGHLIGHT, quads = listOf(quad), opacity = Float.NaN))
        }
        expectThrows<IllegalArgumentException>("NUL in contents") { doc.setAnnotationContents(0, hl, "a\u0000b") }
        check(annotsOf(doc, 0).size == 3, "bad input changes nothing")
    }

    ctx.open(encryptedPdf(), "secret").use { doc ->
        expectStatus(Status.READ_ONLY, "markup on an encrypted document") {
            doc.addMarkup(0, Markup(MarkupKind.NOTE, points = floatArrayOf(10f, 10f)))
        }
    }
}

// A page with a text field, a check box, a combo box, a list with several selections and a signature field.
private fun fillPdf(): ByteArray = pdf(
    "<< /Type /Catalog /Pages 2 0 R /AcroForm << /Fields [5 0 R 6 0 R 7 0 R 8 0 R 9 0 R] " +
        "/DR << /Font << /Helv 4 0 R >> >> /DA (/Helv 0 Tf 0 g) >> >>",
    "<< /Type /Pages /Kids [3 0 R] /Count 1 /MediaBox [0 0 200 200] >>",
    "<< /Type /Page /Parent 2 0 R /Annots [5 0 R 6 0 R 7 0 R 8 0 R 9 0 R] >>",
    "<< /Type /Font /Subtype /Type1 /BaseFont /Helvetica /Encoding /WinAnsiEncoding >>", // 4
    "<< /Type /Annot /Subtype /Widget /FT /Tx /T (name) /Rect [10 160 190 190] /P 3 0 R >>", // 5
    "<< /Type /Annot /Subtype /Widget /FT /Btn /T (agree) /Rect [10 120 30 140] /AS /Off " +
        "/AP << /N << /Yes 10 0 R /Off 11 0 R >> >> >>", // 6
    "<< /Type /Annot /Subtype /Widget /FT /Ch /Ff 131072 /T (size) " +
        "/Opt [[(s) (Small)] [(m) (Medium)] [(l) (Large)]] /Rect [10 80 100 100] >>", // 7
    "<< /Type /Annot /Subtype /Widget /FT /Ch /Ff 2097152 /T (tags) /Opt [(a) (b) (c)] " +
        "/Rect [110 40 190 100] /DA (/Helv 12 Tf 0 g) >>", // 8
    "<< /Type /Annot /Subtype /Widget /FT /Sig /T (sig) /Rect [0 0 0 0] >>", // 9
    stream("/Type /XObject /Subtype /Form /BBox [0 0 20 20]", "0 1 0 rg 0 0 20 20 re f"), // 10
    stream("/Type /XObject /Subtype /Form /BBox [0 0 20 20]", ""), // 11
)

private fun fieldValues(doc: Document, name: String): List<String>? = doc.formFields().firstOrNull { it.name == name }?.values

private fun testFormFill(ctx: Context, dir: File) {
    val file = File(dir, "kotlin-form-fill.pdf")
    file.writeBytes(fillPdf())
    ctx.open(file.path).use { doc ->
        check(!doc.isDirty, "unfilled form")
        doc.setField("name", "Hola \u00d1u (1)")
        check(doc.isDirty, "dirty after setting a field")
        check(fieldValues(doc, "name") == listOf("Hola \u00d1u (1)"), "text field set: ${fieldValues(doc, "name")}")
        doc.setField("agree", "Yes")
        check(fieldValues(doc, "agree") == listOf("Yes"), "check box on")
        doc.setField("agree", null)
        check(fieldValues(doc, "agree") == listOf("Off"), "check box off: ${fieldValues(doc, "agree")}")
        doc.setField("agree", "Yes")
        doc.setField("size", "Medium")
        check(fieldValues(doc, "size") == listOf("m"), "combo box by display text: ${fieldValues(doc, "size")}")
        doc.setField("size", "l")
        check(fieldValues(doc, "size") == listOf("l"), "combo box by export value")
        doc.setFieldValues("tags", listOf("a", "c"))
        check(fieldValues(doc, "tags") == listOf("a", "c"), "list selections: ${fieldValues(doc, "tags")}")
        doc.setFieldValues("tags", emptyList())
        check(fieldValues(doc, "tags")?.isEmpty() == true, "list cleared")
        doc.setFieldValues("tags", listOf("b", "c"))

        // What cannot be set.
        expectStatus(Status.ARGUMENT, "unknown field") { doc.setField("nobody", "x") }
        expectStatus(Status.ARGUMENT, "unknown field, several values") { doc.setFieldValues("nobody", listOf("a")) }
        expectStatus(Status.ARGUMENT, "value not among the options") { doc.setField("size", "XL") }
        expectStatus(Status.ARGUMENT, "check box state it does not have") { doc.setField("agree", "Maybe") }
        expectStatus(Status.ARGUMENT, "several values for a combo box") { doc.setFieldValues("size", listOf("s", "m")) }
        expectStatus(Status.UNSUPPORTED, "signature field") { doc.setField("sig", "x") }
        expectThrows<IllegalArgumentException>("NUL in a value") { doc.setField("name", "a\u0000b") }
        expectThrows<IllegalArgumentException>("NUL in a list value") { doc.setFieldValues("tags", listOf("a\u0000")) }
        check(fieldValues(doc, "size") == listOf("l") && fieldValues(doc, "tags") == listOf("b", "c"),
            "bad input changes nothing")

        doc.save(file.path)
        check(!doc.isDirty, "clean after saving the form")
    }
    ctx.open(file.path).use { doc ->
        check(fieldValues(doc, "name") == listOf("Hola \u00d1u (1)"), "text field after reopening")
        check(fieldValues(doc, "agree") == listOf("Yes"), "check box after reopening")
        check(fieldValues(doc, "size") == listOf("l"), "combo box after reopening")
        check(fieldValues(doc, "tags") == listOf("b", "c"), "list after reopening: ${fieldValues(doc, "tags")}")
    }
    file.delete()
}

private fun testUndo(ctx: Context, dir: File) {
    ctx.open(pages(listOf("", ""), "")).use { doc ->
        check(doc.undoCount == 0 && doc.redoCount == 0, "no steps on a fresh document")
        expectStatus(Status.ARGUMENT, "undo with nothing to take back") { doc.undo() }
        expectStatus(Status.ARGUMENT, "redo with nothing to make again") { doc.redo() }
        val id = doc.addInk(1, listOf(InkStroke(floatArrayOf(100f, 400f, 500f, 400f))), InkStyle(Rgb(1f, 0f, 0f), width = 40f))
        check(doc.undoCount == 1, "one step after ink: ${doc.undoCount}")
        val undone = doc.undo()
        check(undone == 1, "undo returns the page: $undone")
        check(annotsOf(doc, 1).isEmpty(), "ink gone after undo")
        check(!doc.isDirty, "clean after undoing the only edit")
        check(doc.undoCount == 0 && doc.redoCount == 1, "counts after undo")
        val redone = doc.redo()
        check(redone == 1, "redo returns the page: $redone")
        check(annotsOf(doc, 1).map { it.name } == listOf(id), "ink back after redo")
        check(doc.isDirty && doc.undoCount == 1 && doc.redoCount == 0, "state after redo")
    }

    val file = File(dir, "kotlin-undo.pdf")
    file.writeBytes(fillPdf())
    ctx.open(file.path).use { doc ->
        doc.setField("name", "Hola")
        check(fieldValues(doc, "name") == listOf("Hola"), "field set")
        check(doc.undo() == 0, "undo of a field value returns its page")
        check(fieldValues(doc, "name").isNullOrEmpty(), "field cleared by undo: ${fieldValues(doc, "name")}")
        check(!doc.isDirty, "clean after undoing the field")
        doc.redo()
        check(fieldValues(doc, "name") == listOf("Hola"), "field set again by redo")

        // Saved; undo after the save leaves edits to save again.
        doc.save(file.path)
        check(!doc.isDirty && doc.undoCount == 1, "clean after saving, step kept")
        doc.undo()
        check(doc.isDirty, "dirty after undo past a save")
        check(fieldValues(doc, "name").isNullOrEmpty(), "field cleared after the save")
    }
    file.delete()
}

// A view settled over the first pages with the context's disk cache; returns its stats.
private fun diskRun(ctx: Context, bytes: ByteArray) = ctx.open(bytes).use { doc ->
    val app = ViewApp()
    app.view = doc.createView(viewOptions, app.listener)
    app.view.use { view ->
        view.setLayout(viewColumn)
        view.update(Viewport(0.0, 0.0, 600.0, 1000.0, scale = 0.5))
        val list = app.settle()
        check(list.complete, "disk cache view settles")
        view.stats
    }
}

private fun testDiskCache(dir: File) {
    Context().use {
        check(it.diskCacheUsage == 0L, "no disk cache usage")
        expectStatus(Status.UNSUPPORTED, "clear without a disk cache") { it.clearDiskCache() }
    }
    val cache = File(dir, "kotlin-disk-cache")
    cache.deleteRecursively()
    val bytes = viewPdf()
    Context(diskCacheDir = cache.path, diskCacheLimit = 64L shl 20).use { ctx ->
        val first = diskRun(ctx, bytes)
        check(first.fromDisk == 0L, "first run renders")
        check(ctx.diskCacheUsage > 0, "disk cache usage after a view: ${ctx.diskCacheUsage}")
        val second = diskRun(ctx, bytes)
        check(second.fromDisk > 0 && second.diskUsage > 0, "second run reads the disk cache: ${second.fromDisk}")
        ctx.clearDiskCache()
        check(ctx.diskCacheUsage == 0L, "disk cache usage after clearing: ${ctx.diskCacheUsage}")
    }
    cache.deleteRecursively()
}

fun main(args: Array<String>) {
    val dir = File(if (args.isNotEmpty()) args[0] else ".")
    dir.mkdirs()
    val bytes = samplePdf()
    val file = File(dir, "kotlin-test-ünïcode.pdf")
    file.writeBytes(bytes)
    try {
        testVersion()
        Context().use { ctx ->
            testDocument(ctx, file.path, bytes)
            ctx.open(file.path).use { doc ->
                testSearchAndChunks(doc)
                testTools(doc)
                testPage(doc)
                testText(doc)
                testCancel(doc)
                testViewerPrefs(ctx, doc)
            }
            testPasswords(ctx)
            testLinks(ctx)
            testAnnotations(ctx)
            testLayers(ctx)
            testLooks(ctx)
            testOverprint(ctx)
            testGlyphs(dir)
            testThinLines()
            testProgress(ctx)
            testPages(ctx)
            testForms(ctx)
            testFonts()
            testSignatures(ctx)
            testContainers(ctx)
            testContainerSigning(ctx)
            testSigning(ctx, dir)
            testRevisions(ctx)
            testStructure(ctx)
            testImages(ctx)
            testContentBox(ctx)
            testScanCrop(ctx)
            testOcr(ctx)
            testObjectAt(ctx)
            testSnap(ctx)
            testMeasurement(ctx)
            testDisplayProfile(ctx)
            testDiff(ctx)
            testImageTextLines(ctx)
            testHandwriting(ctx)
            testLoader(ctx)
            testThumbnails(ctx)
            testTextDetails(ctx)
            testRepairs(ctx)
            testReader(ctx)
            testFd(ctx, file)
            testFileState(ctx, dir)
            testEditing(ctx, dir)
            testSaveCopy(ctx, dir)
            testCleanScan(ctx, dir)
            testAnnotationGeometry(ctx)
            testErasers(ctx)
            testInkShapes(ctx)
            testInkText(ctx)
            testInkSnap(ctx)
            testMarkup(ctx)
            testFormFill(ctx, dir)
            testUndo(ctx, dir)
            testView(ctx)
        }
        testDiskCache(dir)
        testClosed(bytes)
        testThreads(bytes)
    } catch (e: Throwable) {
        e.printStackTrace()
        ++failures
    } finally {
        file.delete()
    }
    if (failures > 0) {
        System.err.println("kotlin: $failures of $checks checks failed")
        exitProcess(1)
    }
    println("kotlin: all $checks checks passed")
}
