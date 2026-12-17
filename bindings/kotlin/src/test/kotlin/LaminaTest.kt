// SPDX-FileCopyrightText: 2026 SECURE CODE METADYNAMICS SL
// SPDX-License-Identifier: MIT
// Test of the Kotlin bindings on the desktop JVM. Usage: LaminaTest [work directory]. Exit status 1 on failure.
import com.securecmd.laminapdf.BlockKind
import com.securecmd.laminapdf.CancelToken
import com.securecmd.laminapdf.ChunkMode
import com.securecmd.laminapdf.ChunkOptions
import com.securecmd.laminapdf.Context
import com.securecmd.laminapdf.Document
import com.securecmd.laminapdf.LaminaException
import com.securecmd.laminapdf.LaminaPdf
import com.securecmd.laminapdf.PageBox
import com.securecmd.laminapdf.PixelFormat
import com.securecmd.laminapdf.RenderOptions
import com.securecmd.laminapdf.SearchOptions
import com.securecmd.laminapdf.Status
import com.securecmd.laminapdf.Text
import java.io.ByteArrayOutputStream
import java.io.File
import java.nio.ByteBuffer
import java.security.MessageDigest
import java.util.concurrent.CountDownLatch
import java.util.concurrent.atomic.AtomicInteger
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
    } catch (e: LaminaException) {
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
        "<< /Title (Kotlin test) /Author (Lamina) >>",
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
    val v = LaminaPdf.version
    val parts = LaminaPdf.versionString.split('.').map { it.toInt() }
    check(parts.size == 3 && v == (parts[0] shl 16) or (parts[1] shl 8) or parts[2], "version ${LaminaPdf.versionString}")
    val tools = LaminaPdf.toolsJson()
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
        check(doc.metadata("Title") == "Kotlin test" && doc.metadata("Author") == "Lamina", "metadata")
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
    doc.loadPage(1, annotations = false, text = false).use { page ->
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
            }
            testPasswords(ctx)
        }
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
