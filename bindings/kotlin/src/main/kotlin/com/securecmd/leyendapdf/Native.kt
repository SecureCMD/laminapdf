// SPDX-FileCopyrightText: 2026 SECURE CODE METADYNAMICS SL
// SPDX-License-Identifier: MIT
package com.securecmd.leyendapdf

import java.nio.ByteBuffer

// Receivers of results that the native side delivers one at a time. Returning false stops the call.
internal fun interface SearchSink {
    fun hit(page: Int, index: Int, count: Int, snippet: ByteArray, matchOffset: Int, matchLength: Int): Boolean
}

internal fun interface ChunkSink {
    fun chunk(
        text: ByteArray, headings: ByteArray, kind: Int, level: Int, firstPage: Int, firstChar: Int,
        lastPage: Int, endChar: Int, continued: Boolean,
    ): Boolean
}

internal fun interface ProgressSink {
    fun progress(stage: Int, done: Long, total: Long)
}

internal fun ProgressListener?.sink(): ProgressSink? =
    this?.let { l -> ProgressSink { stage, done, total -> l.onProgress(Stage.of(stage), done, total) } }

/** Words of one page image: texts (UTF-8), 8 corners each, confidences (< 0: not said); see [Document.ocr]. */
internal fun interface OcrSink {
    fun recognize(pixels: ByteArray, width: Int, height: Int): Array<Any>
}

internal fun interface ToolSink {
    fun result(text: ByteArray, isError: Boolean, image: ByteArray?, mime: ByteArray?)
}

/**
 * The JNI functions of libleyendapdf_jni. The library is loaded with System.loadLibrary("leyendapdf_jni"), or
 * from the absolute path in the system property "leyendapdf.library" when it is set.
 */
internal object Native {
    init {
        val path = System.getProperty("leyendapdf.library")
        if (path.isNullOrEmpty()) System.loadLibrary("leyendapdf_jni") else System.load(path)
    }

    @JvmStatic external fun version(): Int
    @JvmStatic external fun versionString(): ByteArray
    @JvmStatic external fun toolsJson(): ByteArray

    @JvmStatic external fun contextCreate(
        threads: Int, fontDir: ByteArray?, cacheBudget: Long, diskCacheDir: ByteArray?, diskCacheLimit: Long,
        systemFonts: Boolean,
    ): Long
    @JvmStatic external fun contextDestroy(handle: Long)
    @JvmStatic external fun contextTrim(handle: Long, targetBytes: Long)
    @JvmStatic external fun contextClearDiskCache(handle: Long)
    @JvmStatic external fun contextDiskCacheUsage(handle: Long): Long

    @JvmStatic external fun cancelCreate(): Long
    @JvmStatic external fun cancelFire(handle: Long)
    @JvmStatic external fun cancelReset(handle: Long)
    @JvmStatic external fun cancelDestroy(handle: Long)

    @JvmStatic external fun documentOpenFile(
        context: Long, path: ByteArray, password: ByteArray?, cancel: Long, progress: ProgressSink?,
    ): Long
    @JvmStatic external fun documentOpenMemory(
        context: Long, data: ByteArray, password: ByteArray?, cancel: Long, progress: ProgressSink?,
    ): Long
    @JvmStatic external fun documentOpenFd(
        context: Long, fd: Int, password: ByteArray?, cancel: Long, progress: ProgressSink?,
    ): Long
    @JvmStatic external fun documentOpenReader(
        context: Long, reader: DocumentReader, length: Long, password: ByteArray?, cancel: Long,
        progress: ProgressSink?,
    ): Long
    @JvmStatic external fun documentClose(handle: Long)
    @JvmStatic external fun documentInfo(handle: Long, out: DoubleArray)
    @JvmStatic external fun documentCompletePages(handle: Long)
    @JvmStatic external fun documentFileState(handle: Long): Int
    @JvmStatic external fun documentGeneration(handle: Long): Long
    @JvmStatic external fun documentPageGeneration(handle: Long, index: Int): Long
    @JvmStatic external fun documentIsDirty(handle: Long): Boolean
    @JvmStatic external fun documentSetPointLimits(handle: Long, textureBytes: Long, work: Double)
    @JvmStatic external fun documentUndo(handle: Long): Int
    @JvmStatic external fun documentRedo(handle: Long): Int
    @JvmStatic external fun documentUndoCount(handle: Long): Int
    @JvmStatic external fun documentRedoCount(handle: Long): Int
    @JvmStatic external fun documentViewerPrefs(handle: Long, out: IntArray)
    @JvmStatic external fun documentFingerprint(handle: Long): ByteArray
    @JvmStatic external fun documentMetadata(handle: Long, key: ByteArray): ByteArray?
    @JvmStatic external fun documentXmp(handle: Long): ByteArray?
    @JvmStatic external fun documentPageLabel(handle: Long, index: Int): ByteArray?
    @JvmStatic external fun documentPageFromLabel(handle: Long, label: ByteArray): Int
    @JvmStatic external fun documentPageBox(handle: Long, index: Int, out: DoubleArray)
    @JvmStatic external fun documentThumbnailSize(handle: Long, index: Int, out: IntArray)
    @JvmStatic external fun documentThumbnail(
        handle: Long, index: Int, pixels: ByteArray, width: Int, height: Int, stride: Int, format: Int,
    )
    @JvmStatic external fun documentOutline(handle: Long): Packed
    @JvmStatic external fun documentFindDest(handle: Long, name: ByteArray): Packed?
    @JvmStatic external fun documentRepairs(handle: Long): IntArray
    @JvmStatic external fun documentFormInfo(handle: Long): IntArray
    @JvmStatic external fun documentForm(handle: Long): Packed
    @JvmStatic external fun documentFonts(handle: Long, cancel: Long): Packed
    @JvmStatic external fun documentAttachments(handle: Long): Packed
    @JvmStatic external fun documentAttachmentData(handle: Long, index: Int): ByteArray?
    @JvmStatic external fun documentStructure(handle: Long): Packed
    @JvmStatic external fun documentSignatures(handle: Long): Packed
    @JvmStatic external fun documentRevisions(handle: Long): Packed
    @JvmStatic external fun documentOpenRevision(handle: Long, index: Int, password: ByteArray?): Long
    @JvmStatic external fun documentLayers(handle: Long): Long
    @JvmStatic external fun documentSearch(
        handle: Long, query: ByteArray, matchCase: Boolean, matchDiacritics: Boolean, wholeWord: Boolean,
        first: Int, last: Int, context: Int, cancel: Long, sink: SearchSink,
    )
    @JvmStatic external fun documentChunks(
        handle: Long, mode: Int, maxChars: Int, markdown: Boolean, headersFooters: Boolean, first: Int, last: Int,
        cancel: Long, sink: ChunkSink,
    )
    @JvmStatic external fun documentAddInk(
        handle: Long, page: Int, points: Array<FloatArray>, widths: Array<FloatArray?>, style: FloatArray, blend: Int,
    ): ByteArray
    @JvmStatic external fun documentSetInkStyle(handle: Long, page: Int, id: ByteArray, style: FloatArray, blend: Int)
    @JvmStatic external fun documentDeleteAnnot(handle: Long, page: Int, id: ByteArray)
    @JvmStatic external fun documentErase(
        handle: Long, page: Int, path: FloatArray, mode: Int, radius: Double, flags: Int,
    ): Int
    @JvmStatic external fun strokeIsScribble(points: FloatArray): Boolean
    @JvmStatic external fun fitShape(
        points: Array<FloatArray>, widths: Array<FloatArray?>, tolerance: Double, out: FloatArray,
    ): DoubleArray
    @JvmStatic external fun documentAddShape(
        handle: Long, page: Int, ints: IntArray, points: FloatArray, box: DoubleArray, style: FloatArray,
    ): ByteArray
    @JvmStatic external fun documentTransformAnnots(handle: Long, page: Int, ids: Array<ByteArray>, matrix: DoubleArray)
    @JvmStatic external fun documentRestyleAnnots(
        handle: Long, page: Int, ids: Array<ByteArray>, what: Int, color: FloatArray, width: Float, opacity: Float,
    )
    @JvmStatic external fun textSnapInk(handle: Long, points: FloatArray, options: DoubleArray): DoubleArray
    @JvmStatic external fun pageSnapInkLines(
        handle: Long, points: FloatArray, options: DoubleArray, resolution: Double, cancel: Long,
    ): DoubleArray
    @JvmStatic external fun documentSnapInk(
        handle: Long, page: Int, inkId: ByteArray, ints: IntArray, quads: DoubleArray, margin: Double,
    ): ByteArray
    @JvmStatic external fun documentUnsnapInk(handle: Long, page: Int, id: ByteArray): ByteArray
    @JvmStatic external fun documentSetInkText(
        handle: Long, page: Int, id: ByteArray, texts: Array<ByteArray>, quads: DoubleArray,
    )
    @JvmStatic external fun pageAnnotsFind(
        handle: Long, query: ByteArray, matchCase: Boolean, matchDiacritics: Boolean, wholeWord: Boolean,
    ): DoubleArray
    @JvmStatic external fun pageAnnotsLasso(handle: Long, polygon: DoubleArray, fraction: Double): IntArray
    @JvmStatic external fun textLasso(handle: Long, polygon: DoubleArray): IntArray
    @JvmStatic external fun documentAddMarkup(
        handle: Long, page: Int, ints: IntArray, quads: DoubleArray, points: FloatArray, rect: DoubleArray,
        floats: FloatArray, text: ByteArray?, contents: ByteArray?, author: ByteArray?,
    ): ByteArray
    @JvmStatic external fun documentSetMarkup(
        handle: Long, page: Int, id: ByteArray, ints: IntArray, quads: DoubleArray, points: FloatArray,
        rect: DoubleArray, floats: FloatArray, text: ByteArray?, contents: ByteArray?, author: ByteArray?,
    )
    @JvmStatic external fun documentSetAnnotContents(handle: Long, page: Int, id: ByteArray, contents: ByteArray?)
    @JvmStatic external fun documentSetField(handle: Long, name: ByteArray, value: ByteArray?)
    @JvmStatic external fun documentSetFieldValues(handle: Long, name: ByteArray, values: Array<ByteArray>)
    @JvmStatic external fun documentSave(handle: Long, path: ByteArray)
    @JvmStatic external fun documentSaveFd(handle: Long, fd: Int, append: Boolean)
    @JvmStatic external fun documentSaveCopy(handle: Long, path: ByteArray, decrypt: Boolean)
    @JvmStatic external fun signPrepare(handle: Long, certificate: ByteArray, chain: Array<ByteArray>, keyType: Int, digest: Int,
                                        field: ByteArray?, page: Int, rect: FloatArray?, reason: ByteArray?,
                                        location: ByteArray?, contact: ByteArray?, time: Long, reserve: Long, policy: Int,
                                        certify: Int, text: ByteArray?, look: FloatArray, font: ByteArray?,
                                        imageRgba: ByteArray?, imageDims: IntArray, imageJpeg: ByteArray?, ints: IntArray,
                                        pages: IntArray?, tsaPolicy: ByteArray?): Long
    @JvmStatic external fun signSessionSetTimestamp(handle: Long, reply: ByteArray)
    @JvmStatic external fun timestampPrepare(document: Long, field: ByteArray?, digest: Int, reserve: Long, policy: ByteArray?): Long
    @JvmStatic external fun validationBegin(document: Long): Long
    @JvmStatic external fun validationClose(handle: Long)
    @JvmStatic external fun validationCertificates(handle: Long): Array<ByteArray>
    @JvmStatic external fun validationNeedCount(handle: Long): Int
    @JvmStatic external fun validationNeed(handle: Long, index: Int): Packed
    @JvmStatic external fun validationRequest(handle: Long, index: Int): ByteArray?
    @JvmStatic external fun validationAdd(handle: Long, data: ByteArray)
    @JvmStatic external fun validationApply(handle: Long, document: Long)
    @JvmStatic external fun signSessionData(handle: Long, what: Int): ByteArray?
    @JvmStatic external fun signSessionLoad(data: ByteArray): Long
    @JvmStatic external fun signSessionSetSignature(handle: Long, value: ByteArray, raw: Boolean)
    @JvmStatic external fun signSessionWrite(handle: Long, document: Long, path: ByteArray)
    @JvmStatic external fun signSessionClose(handle: Long)
    @JvmStatic external fun documentSignatureCertificates(handle: Long): Array<ByteArray?>
    @JvmStatic external fun certificateInfo(data: ByteArray): Packed
    @JvmStatic external fun asicOpen(context: Long, data: ByteArray, nameHint: ByteArray?): Long
    @JvmStatic external fun asicClose(handle: Long)
    @JvmStatic external fun asicInfo(handle: Long): Packed
    @JvmStatic external fun asicBlobs(handle: Long): Array<ByteArray?>
    @JvmStatic external fun asicCreate(
        context: Long, kind: Int, names: Array<ByteArray>, data: Array<ByteArray>, time: Long,
    ): Long
    @JvmStatic external fun asicData(handle: Long): ByteArray
    @JvmStatic external fun asicSignPrepare(
        handle: Long, certificate: ByteArray, chain: Array<ByteArray>, keyType: Int, digest: Int,
        objects: Array<ByteArray>?, rootfile: ByteArray?, time: Long, policy: Int, commitment: Int,
        country: ByteArray?, locality: ByteArray?, tsaPolicy: ByteArray?,
    ): Long
    @JvmStatic external fun asicTimestampPrepare(handle: Long, digest: Int, policy: ByteArray?): Long
    @JvmStatic external fun asicSessionData(handle: Long, what: Int): ByteArray?
    @JvmStatic external fun asicSessionLoad(data: ByteArray): Long
    @JvmStatic external fun asicSessionSetSignature(handle: Long, value: ByteArray, raw: Boolean)
    @JvmStatic external fun asicSessionSetTimestamp(handle: Long, reply: ByteArray)
    @JvmStatic external fun asicSessionWrite(handle: Long, asic: Long): Long
    @JvmStatic external fun asicSessionClose(handle: Long)
    @JvmStatic external fun asicValidationBegin(asic: Long): Long
    @JvmStatic external fun asicValidationApply(validation: Long, asic: Long, signature: Int): Long
    @JvmStatic external fun signCheck(handle: Long): IntArray
    @JvmStatic external fun documentSaveCleanScans(handle: Long, path: ByteArray, resolution: Double, cancel: Long)
    @JvmStatic external fun documentOcr(
        handle: Long, first: Int, count: Int, sink: OcrSink, name: ByteArray, version: ByteArray?,
        deterministic: Boolean, resolution: Double, languages: ByteArray?, pages: Int, clean: Boolean,
        minConfidence: Float, cancel: Long,
    ): Int
    @JvmStatic external fun documentOcrInfo(handle: Long, page: Int, ints: IntArray): Array<ByteArray>?
    @JvmStatic external fun documentRemoveOcr(handle: Long, page: Int)
    @JvmStatic external fun documentArrangePages(handle: Long, order: IntArray)
    @JvmStatic external fun documentRotatePages(handle: Long, pages: IntArray, degrees: Int)
    @JvmStatic external fun documentExtractPages(handle: Long, order: IntArray, path: ByteArray, decrypt: Boolean)
    @JvmStatic external fun documentInsertBlankPages(
        handle: Long, at: Int, count: Int, width: Double, height: Double, kind: Int, spacing: Double,
    )
    @JvmStatic external fun documentInsertPages(handle: Long, at: Int, src: Long, pages: IntArray?)
    @JvmStatic external fun documentSetPageMargins(handle: Long, page: Int, margins: DoubleArray)
    @JvmStatic external fun documentPageMargins(handle: Long, page: Int, out: DoubleArray)
    @JvmStatic external fun standardStamp(index: Int): ByteArray?
    @JvmStatic external fun stampLabel(name: ByteArray, rgb: FloatArray): ByteArray?
    @JvmStatic external fun documentAddImageStamp(
        handle: Long, page: Int, rect: DoubleArray, rgba: ByteArray?, dims: IntArray, jpeg: ByteArray?,
        opacity: Float, name: ByteArray?, contents: ByteArray?, author: ByteArray?,
    ): ByteArray
    @JvmStatic external fun documentSetAnnotRect(handle: Long, page: Int, id: ByteArray, rect: DoubleArray)
    @JvmStatic external fun documentAddOutlineItem(
        handle: Long, parent: Int, before: Int, title: ByteArray?, ints: IntArray, top: Double, color: FloatArray?,
    ): Int
    @JvmStatic external fun documentSetOutlineItem(
        handle: Long, index: Int, title: ByteArray?, ints: IntArray, top: Double, color: FloatArray?,
    )
    @JvmStatic external fun documentExportXfdf(handle: Long, what: Int, fileName: ByteArray?): ByteArray
    @JvmStatic external fun documentImportXfdf(handle: Long, data: ByteArray, what: Int): IntArray
    @JvmStatic external fun documentMoveOutlineItem(handle: Long, index: Int, parent: Int, before: Int)
    @JvmStatic external fun documentDeleteOutlineItem(handle: Long, index: Int)
    @JvmStatic external fun documentSetAnnotHidden(handle: Long, page: Int, id: ByteArray, hidden: Boolean)
    @JvmStatic external fun documentSetAnnotLayer(handle: Long, page: Int, id: ByteArray, layer: ByteArray?)
    @JvmStatic external fun documentAddFileAnnot(
        handle: Long, page: Int, x: Double, y: Double, data: ByteArray, fileName: ByteArray, mimeType: ByteArray?,
        description: ByteArray?, icon: Int, color: FloatArray?, contents: ByteArray?, author: ByteArray?,
    ): ByteArray
    @JvmStatic external fun toolCall(handle: Long, name: ByteArray, arguments: ByteArray?, cancel: Long, sink: ToolSink)

    @JvmStatic external fun layersClose(handle: Long)
    @JvmStatic external fun layersState(handle: Long): Packed
    @JvmStatic external fun layersSetVisible(handle: Long, index: Int, visible: Boolean)
    @JvmStatic external fun layersApplyConfig(handle: Long, config: Int)
    @JvmStatic external fun layersApplyIntent(handle: Long, intent: Int)

    @JvmStatic external fun pageLoad(
        document: Long, index: Int, annotations: Int, text: Boolean, intent: Int, cancel: Long,
        progress: ProgressSink?,
    ): Long
    @JvmStatic external fun pageClose(handle: Long)
    @JvmStatic external fun pageBox(handle: Long, out: DoubleArray)
    @JvmStatic external fun pageViewportCount(handle: Long): Int
    @JvmStatic external fun pageViewportGet(handle: Long, index: Int, box: DoubleArray, strings: Array<String?>): Int
    @JvmStatic external fun pageViewportAt(handle: Long, x: Double, y: Double): Int
    @JvmStatic external fun pageMeasurePoint(handle: Long, x: Double, y: Double, out: DoubleArray): Int
    @JvmStatic external fun pageGeoToPoint(handle: Long, viewport: Int, lat: Double, lon: Double, out: DoubleArray)
    @JvmStatic external fun pageMeasure(handle: Long, xy: DoubleArray, area: Boolean, out: DoubleArray): String
    @JvmStatic external fun pageSnap(handle: Long, x: Double, y: Double, radius: Double, kinds: Int, out: DoubleArray): Int
    @JvmStatic external fun pageObjectAt(handle: Long, x: Double, y: Double, tolerance: Double, ints: IntArray, doubles: DoubleArray, strings: Array<String?>)
    @JvmStatic external fun pageContentBox(handle: Long, resolution: Double, threshold: Int, minSize: Double, cancel: Long, out: DoubleArray)
    @JvmStatic external fun pageLines(handle: Long, region: DoubleArray, resolution: Double, cancel: Long): Long
    @JvmStatic external fun pageHandwriting(handle: Long, resolution: Double, allPages: Boolean, cancel: Long): DoubleArray
    @JvmStatic external fun greyLines(grey: ByteArray, width: Int, height: Int, stride: Int): Long
    @JvmStatic external fun linesData(handle: Long): DoubleArray
    @JvmStatic external fun linesClose(handle: Long)
    @JvmStatic external fun pageScanSkew(handle: Long): Double
    @JvmStatic external fun pageScanCrop(handle: Long, resolution: Double, minSize: Double, margin: Double, cancel: Long, out: DoubleArray)
    @JvmStatic external fun documentScanCrops(
        handle: Long, first: Int, count: Int, resolution: Double, minSize: Double, margin: Double, cancel: Long,
    ): DoubleArray
    @JvmStatic external fun pageGeneration(handle: Long): Long
    @JvmStatic external fun pageDropped(handle: Long): Int
    @JvmStatic external fun pageProblems(handle: Long): Int
    @JvmStatic external fun pageLinks(handle: Long): Packed
    @JvmStatic external fun pageAnnots(handle: Long): Packed
    @JvmStatic external fun pageAnnotFile(handle: Long, index: Int): ByteArray?
    @JvmStatic external fun pageImages(handle: Long): Packed
    @JvmStatic external fun fitMatrix(box: DoubleArray, width: Int, zoom: Double, out: DoubleArray)
    @JvmStatic external fun fitHeight(box: DoubleArray, width: Int): Int
    @JvmStatic external fun regionMatrix(
        box: DoubleArray, x0: Double, y0: Double, x1: Double, y1: Double, width: Int, out: DoubleArray,
    ): Int
    @JvmStatic external fun pageRender(
        handle: Long, pixels: ByteArray, width: Int, height: Int, stride: Int, format: Int, matrix: DoubleArray,
        background: Int, threads: Int, thinLines: Int, look: IntArray, cancel: Long, layers: Long, display: Long,
    )
    @JvmStatic external fun pageRenderBuffer(
        handle: Long, buffer: ByteBuffer, width: Int, height: Int, stride: Int, format: Int, matrix: DoubleArray,
        background: Int, threads: Int, thinLines: Int, look: IntArray, cancel: Long, layers: Long, display: Long,
    )
    @JvmStatic external fun pageDiff(a: Long, b: Long, doubles: DoubleArray, ints: IntArray, cancel: Long): Long
    @JvmStatic external fun diffData(handle: Long): DoubleArray
    @JvmStatic external fun diffMask(handle: Long, out: ByteArray)
    @JvmStatic external fun diffClose(handle: Long)
    @JvmStatic external fun loaderCreate(context: Long, length: Long): Long
    @JvmStatic external fun loaderDestroy(handle: Long)
    @JvmStatic external fun loaderAdd(handle: Long, offset: Long, data: ByteArray, from: Int, count: Int)
    @JvmStatic external fun loaderNeeded(handle: Long): LongArray
    @JvmStatic external fun loaderReceived(handle: Long): Long
    @JvmStatic external fun loaderOpen(handle: Long, password: ByteArray?): Long
    @JvmStatic external fun documentPageReady(handle: Long, index: Int): Boolean
    @JvmStatic external fun displayProfileCreate(icc: ByteArray): Long
    @JvmStatic external fun displayProfileDestroy(handle: Long)
    @JvmStatic external fun displayProfileName(handle: Long): String
    @JvmStatic external fun displayProfileIsSrgb(handle: Long): Boolean
    @JvmStatic external fun displayColor(handle: Long, rgb: Int): Int

    @JvmStatic external fun viewCreate(
        document: Long, settings: IntArray, memoryBudget: Long, listener: WakeListener?,
    ): Long
    @JvmStatic external fun viewDestroy(handle: Long)
    @JvmStatic external fun viewSetLayout(handle: Long, rects: DoubleArray)
    @JvmStatic external fun viewSetCrops(handle: Long, boxes: DoubleArray)
    @JvmStatic external fun viewSetRender(
        handle: Long, background: Int, thinLines: Int, look: IntArray, layers: Long, display: Long,
    )
    @JvmStatic external fun viewUpdate(handle: Long, area: DoubleArray, flags: Int)
    @JvmStatic external fun viewTakeReady(handle: Long, cap: Int): Packed
    @JvmStatic external fun viewFreePixels(handle: Long, id: Long)
    @JvmStatic external fun viewCopyPixels(
        pixels: Long, srcStride: Long, width: Int, height: Int, buffer: ByteBuffer, dstStride: Int,
    )
    @JvmStatic external fun viewTakeEvicted(handle: Long, cap: Int): LongArray
    @JvmStatic external fun viewDrawList(handle: Long, ids: LongArray, rects: DoubleArray, state: IntArray): Int
    @JvmStatic external fun viewStats(handle: Long, counts: LongArray, times: DoubleArray)
    @JvmStatic external fun viewTileInfos(handle: Long): Packed

    @JvmStatic external fun pageText(page: Long): Long
    @JvmStatic external fun textClose(handle: Long)
    @JvmStatic external fun textCount(handle: Long): Int
    @JvmStatic external fun textUtf8(handle: Long, index: Int, count: Int): ByteArray
    @JvmStatic external fun textPlain(handle: Long, index: Int, count: Int): ByteArray
    @JvmStatic external fun textMarkdown(handle: Long, flags: Int): ByteArray
    @JvmStatic external fun textJson(handle: Long): ByteArray
    @JvmStatic external fun textSnippet(handle: Long, index: Int, count: Int, context: Int, out: IntArray): ByteArray
    @JvmStatic external fun textFind(
        handle: Long, query: ByteArray, matchCase: Boolean, matchDiacritics: Boolean, wholeWord: Boolean, start: Int,
        out: IntArray,
    ): Boolean
    @JvmStatic external fun textChars(handle: Long, index: Int, count: Int): Packed
    @JvmStatic external fun textBlocks(handle: Long): Packed
    @JvmStatic external fun textFont(handle: Long, font: Int, style: IntArray): ByteArray?
    @JvmStatic external fun textHit(handle: Long, x: Double, y: Double, tolerance: Double): Int
    @JvmStatic external fun textWord(handle: Long, index: Int, first: IntArray): Int
    @JvmStatic external fun textSelection(handle: Long, index: Int, count: Int): DoubleArray
    @JvmStatic external fun textFindMcid(handle: Long, mcid: Int, start: Int, out: IntArray): Boolean
}

/**
 * Records of a list built by the native side in one call: integers, doubles and strings (UTF-8, null where the
 * C API gives NULL), read back in the order they were written.
 */
internal class Packed(
    @JvmField val ints: IntArray,
    @JvmField val doubles: DoubleArray,
    @JvmField val strings: Array<ByteArray?>,
) {
    private var i = 0
    private var d = 0
    private var s = 0

    fun int(): Int = ints[i++]
    fun bool(): Boolean = ints[i++] != 0
    fun long(): Long = (int().toLong() shl 32) or (int().toLong() and 0xFFFFFFFFL)
    fun double(): Double = doubles[d++]
    fun float(): Float = doubles[d++].toFloat()
    fun string(): String = strings[s++]?.utf8() ?: ""
    fun stringOrNull(): String? = strings[s++]?.utf8()
    fun quad(): Quad = Quad(double(), double(), double(), double(), double(), double(), double(), double())
    fun quads(): List<Quad> = List(int()) { quad() }
    fun rgb(): Rgb = Rgb(float(), float(), float())

    fun action(): Action {
        val kind = ActionKind.entries.getOrElse(int()) { ActionKind.OTHER }
        val page = int().takeIf { it >= 0 }
        val fit = Fit.entries.getOrElse(int()) { Fit.NONE }
        val newWindow = bool()
        return Action(
            kind, page, fit, double(), double(), double(), double(), double(), stringOrNull(), stringOrNull(),
            stringOrNull(), newWindow,
        )
    }

    inline fun <T> list(item: Packed.() -> T): List<T> = List(int()) { item() }
}

internal fun ByteArray.utf8(): String = String(this, Charsets.UTF_8)

// UTF-8 for a C string; a string with a NUL character cannot be passed.
internal fun String.cString(): ByteArray {
    require(indexOf('\u0000') < 0) { "string contains a NUL character" }
    return toByteArray(Charsets.UTF_8)
}

// A byte offset into UTF-8 bytes as an offset into the decoded string.
internal fun ByteArray.charOffset(byteOffset: Int): Int =
    String(this, 0, byteOffset.coerceIn(0, size), Charsets.UTF_8).length
