// SPDX-FileCopyrightText: 2026 SECURE CODE METADYNAMICS SL
// SPDX-License-Identifier: MIT
//
// An open PDF document.
import CLeyendaPDF
import Foundation

/// An open PDF document. Pages are numbered from 0, as in the C API (the tools for AI agents number them
/// from 1 in their JSON arguments and results).
///
/// A document may be used from any number of threads at once. It is closed by `close()` or when it is
/// deinitialised; `close()` must not run while another thread is using the document. Pages and texts loaded
/// from it keep it alive until they are closed.
public final class Document: @unchecked Sendable {
    let handle: Handle

    init(_ pointer: OpaquePointer) {
        handle = Handle(pointer, kind: "document") { lp_document_close($0) }
    }

    /// Opens the file at `path`. Throws `LeyendaError` with status `.password` when the document is encrypted
    /// and the password is missing or wrong, and with `.cancelled` when `cancel` fires. `progress` hears of
    /// `.repair` while a damaged file is rebuilt.
    public convenience init(context: Context, path: String, password: String? = nil, cancel: CancelToken? = nil,
                            progress: ProgressHandler? = nil) throws {
        let ctx = try context.handle.get()
        var out: OpaquePointer?
        let status = try withOpenOptions(password, cancel, progress) { o in lp_document_open_file(ctx, path, o, &out) }
        try withExtendedLifetime(context) { try check(status) }
        self.init(out!)
    }

    /// Opens a local file.
    public convenience init(context: Context, url: URL, password: String? = nil, cancel: CancelToken? = nil,
                            progress: ProgressHandler? = nil) throws {
        guard url.isFileURL else { throw argumentError("not a file URL: \(url)") }
        try self.init(context: context, path: url.path, password: password, cancel: cancel, progress: progress)
    }

    /// Opens a document from bytes in memory; the bytes are copied. `cancel` and `progress` as for a path.
    public convenience init(context: Context, data: Data, password: String? = nil, cancel: CancelToken? = nil,
                            progress: ProgressHandler? = nil) throws {
        let ctx = try context.handle.get()
        let length = data.count
        guard let copy = malloc(max(length, 1)) else { throw LeyendaError(status: .memory, message: "out of memory") }
        data.copyBytes(to: copy.assumingMemoryBound(to: UInt8.self), count: length)
        var out: OpaquePointer?
        // The library frees the copy when the document is gone, or at once when the call fails.
        let status = try withOpenOptions(password, cancel, progress) { o in
            lp_document_open_memory(ctx, copy, length, o, { free($0) }, copy, &out)
        }
        try withExtendedLifetime(context) { try check(status) }
        self.init(out!)
    }

    /// Opens the file open as descriptor `fileDescriptor`. The descriptor stays the caller's: it is neither
    /// closed nor kept, and may be closed after the call. Throws `.unsupported` where descriptors are not
    /// available.
    public convenience init(context: Context, fileDescriptor: Int32, password: String? = nil,
                            cancel: CancelToken? = nil, progress: ProgressHandler? = nil) throws {
        let ctx = try context.handle.get()
        var out: OpaquePointer?
        let status = try withOpenOptions(password, cancel, progress) { o in
            lp_document_open_fd(ctx, fileDescriptor, o, &out)
        }
        try withExtendedLifetime(context) { try check(status) }
        self.init(out!)
    }

    /// Opens a document of `length` bytes from a source that reads at an offset, for files that cannot be
    /// opened by path or descriptor. The whole document is read while it is opened, on the calling thread;
    /// `read` is released once, at the latest when the document is gone. `progress` hears of `.read` as the
    /// bytes are read, then as for a path.
    /// - Parameter read: copies the bytes at `offset` into `buffer` and returns how many it copied; 0 or a
    ///   thrown error is a read failure.
    public convenience init(context: Context, length: UInt64, password: String? = nil, cancel: CancelToken? = nil,
                            progress: ProgressHandler? = nil,
                            read: @escaping (_ offset: UInt64, _ buffer: UnsafeMutableRawBufferPointer) throws -> Int)
        throws {
        let ctx = try context.handle.get()
        var reader = lp_reader()
        lp_reader_init(&reader)
        reader.length = length
        reader.read = { user, offset, dst, count in
            guard let user, let dst else { return 0 }
            let source = Unmanaged<ReadSource>.fromOpaque(user).takeUnretainedValue()
            let n = (try? source.read(offset, UnsafeMutableRawBufferPointer(start: dst, count: count))) ?? 0
            return n > 0 ? min(n, count) : 0
        }
        // The library calls close exactly once, at the latest when the document is gone.
        reader.close = { user in
            if let user { Unmanaged<ReadSource>.fromOpaque(user).release() }
        }
        reader.user = Unmanaged.passRetained(ReadSource(read)).toOpaque()
        var out: OpaquePointer?
        let status = try withOpenOptions(password, cancel, progress) { o in
            lp_document_open_reader(ctx, &reader, o, &out)
        }
        try withExtendedLifetime(context) { try check(status) }
        self.init(out!)
    }

    /// Releases the document now rather than when it is deinitialised. Further calls on it throw.
    public func close() { handle.close() }

    // MARK: - Information

    public func info() throws -> DocumentInfo {
        var i = lp_document_info()
        lp_document_info_init(&i)
        try check(lp_document_get_info(try handle.get(), &i))
        return DocumentInfo(pageCount: Int(i.page_count), pagesComplete: flag(i.pages_complete),
                            encrypted: flag(i.encrypted), repaired: flag(i.repaired), permissions: i.permissions,
                            pdfVersion: i.pdf_version > 0 ? i.pdf_version : nil)
    }

    /// The number of pages (see `DocumentInfo.pageCount`).
    public var pageCount: Int {
        get throws { try info().pageCount }
    }

    /// Reads the rest of the page tree, so that the page count is final.
    public func completePages() throws {
        try check(lp_document_complete_pages(try handle.get()))
    }

    /// A document information entry ("Title", "Author", "Subject", "Keywords", "Creator", "Producer",
    /// "CreationDate", "ModDate", or any other key); nil when absent. Dates are returned as written, e.g.
    /// "D:20240131120000+01'00'".
    public func metadata(_ key: String) throws -> String? {
        let d = try handle.get()
        return readOptionalString { lp_document_metadata(d, key, $0, $1) }
    }

    /// The XMP metadata packet; nil when there is none.
    public func xmp() throws -> String? {
        let d = try handle.get()
        return readOptionalString { lp_document_xmp(d, $0, $1) }
    }

    /// An identity of the file as 64 hexadecimal digits: the same for the same bytes wherever the file is
    /// and whatever its name. It is computed from part of the bytes, so it is not a checksum of the file.
    public func fingerprint() throws -> String {
        let d = try handle.get()
        var buf = [CChar](repeating: 0, count: 65)
        try check(lp_document_fingerprint(d, &buf))
        return buf.withUnsafeBufferPointer { String(cString: $0.baseAddress!) }
    }

    /// Whether the file the document was opened from (by path or descriptor) changed since it was opened.
    /// Close the document and open the file again to see the new version.
    public func fileState() throws -> FileState {
        FileState(rawValue: Int(lp_document_file_state(try handle.get()).rawValue)) ?? .unknown
    }

    /// How the file asks to be shown at first (page layout, page mode and viewer preferences). An app may
    /// use these as the document's defaults; the reader's own choice wins.
    public func viewerPreferences() throws -> ViewerPreferences {
        var p = lp_viewer_prefs()
        lp_viewer_prefs_init(&p)
        try check(lp_document_viewer_prefs(try handle.get(), &p))
        return ViewerPreferences(p)
    }

    /// The label of page `index` ("iv", "A-3", …); nil when the document defines none for it.
    public func pageLabel(_ index: Int) throws -> String? {
        let d = try handle.get()
        let i = try cInt(index, "index")
        return readOptionalString { lp_document_page_label(d, i, $0, $1) }
    }

    /// The first page whose label is `label`; nil when none has it.
    public func page(label: String) throws -> Int? {
        optionalIndex(lp_document_page_from_label(try handle.get(), label))
    }

    /// Resolves the named destination `name` to an action of kind `.goTo` with its page and view; nil when
    /// the document has no destination of that name.
    public func destination(named name: String) throws -> Action? {
        let d = try handle.get()
        var a = lp_action()
        lp_action_init(&a)
        let status = lp_document_find_dest(d, name, &a)
        if status == LP_ERR_ARGUMENT { return nil }
        try check(status)
        return Action(a)
    }

    /// Damage found in the file and worked around so far, in code order. Objects and streams are read as
    /// they are needed, so the report grows as the document is used. Empty for a file without damage. Per-page
    /// effects are in `Page.problems`.
    public func repairs() throws -> [Repair] {
        let d = try handle.get()
        var n = lp_document_repairs(d, nil, 0)
        while n > 0 {
            var buf = [lp_repair](repeating: lp_repair(), count: Int(n))
            let got = lp_document_repairs(d, &buf, n)
            if got <= n {
                return buf.prefix(Int(got)).map {
                    Repair(code: RepairCode(rawValue: Int($0.code.rawValue)) ?? .unknown, count: Int($0.count))
                }
            }
            n = got
        }
        return []
    }

    /// Whether page `index` and all it draws with have arrived (always, for a document not opened from a
    /// `Loader`); when not, the missing ranges are added to `Loader.needed`.
    public func isPageReady(_ index: Int) throws -> Bool {
        let s = lp_document_page_ready(try handle.get(), Int32(index))
        if s == LP_ERR_PENDING { return false }
        try check(s)
        return true
    }

    /// The geometry of page `index` without interpreting the page.
    public func pageBox(_ index: Int) throws -> PageBox {
        var b = lp_page_box()
        lp_page_box_init(&b)
        try check(lp_document_page_box(try handle.get(), try cInt(index, "index"), &b))
        return PageBox(b)
    }

    /// Crops of the same size for `count` pages from `first`, as `Page.scanCrop` finds them, for the pages of a
    /// book: the largest content plus the margins, each placed around its page's content with the tops lined up,
    /// and kept within its crop box. Pages that show nothing get their whole crop box.
    public func scanCrops(first: Int, count: Int, resolution: Double = 1.5, minSize: Double = 2, margin: Double = 12,
                          cancel: CancelToken? = nil) throws -> [PageRect] {
        let f = try cInt(first, "first"), n = try cInt(count, "count")
        guard count > 0, count <= Int(Int32.max) / 4 else { throw argumentError("count out of range") }
        var o = scanCropOptions(resolution: resolution, minSize: minSize, margin: margin)
        let d = try handle.get()
        var r = [Double](repeating: 0, count: count * 4)
        try withCancel(cancel) { c in
            o.cancel = c
            let status = r.withUnsafeMutableBufferPointer { lp_document_scan_crops(d, f, n, &o, $0.baseAddress!) }
            o.cancel = nil
            try check(status)
        }
        return (0..<count).map { PageRect(x0: r[4 * $0], y0: r[4 * $0 + 1], x1: r[4 * $0 + 2], y1: r[4 * $0 + 3]) }
    }

    /// The size in pixels of the thumbnail image the file stores for page `index`, without loading the page;
    /// nil when the page stores none.
    public func thumbnailSize(_ index: Int) throws -> (width: Int, height: Int)? {
        var w: Int32 = 0
        var h: Int32 = 0
        try check(lp_document_thumbnail_size(try handle.get(), try cInt(index, "index"), &w, &h))
        return w > 0 && h > 0 ? (Int(w), Int(h)) : nil
    }

    /// Draws the thumbnail image the file stores for page `index`, scaled to `width` x `height` pixels, on
    /// white and opaque, without loading the page. The height defaults to the stored image's proportions
    /// (rounded, at least 1). Returns nil when the page stores none; throws when it cannot be read.
    public func thumbnail(_ index: Int, width: Int, height: Int? = nil) throws -> Bitmap? {
        let w = try cInt(width, "width")
        guard w > 0 else { throw argumentError("width must be positive") }
        if let height { guard try cInt(height, "height") > 0 else { throw argumentError("height must be positive") } }
        guard let size = try thumbnailSize(index) else { return nil }
        let h = try cInt(height ?? max(1, (width * size.height + size.width / 2) / size.width), "height")
        let (count, overflow) = width.multipliedReportingOverflow(by: Int(h))
        guard !overflow, count <= Int.max / 4 else { throw argumentError("bitmap too large") }
        let doc = try handle.get()
        let i = try cInt(index, "index")
        var pixels = Data(count: count * 4)
        let status = pixels.withUnsafeMutableBytes { px -> lp_status in
            var bm = lp_bitmap(pixels: px.baseAddress, width: w, height: h, stride: width * 4,
                               format: LP_RGBA8_PREMULTIPLIED)
            return lp_document_thumbnail(doc, i, &bm)
        }
        try check(status)
        return Bitmap(width: width, height: Int(h), pixels: pixels)
    }

    /// The outline (bookmarks) in pre-order; empty when the document has none.
    public func outline() throws -> [OutlineItem] {
        var o: OpaquePointer?
        try check(lp_document_outline(try handle.get(), &o))
        defer { lp_outline_close(o) }
        let n = lp_outline_count(o)
        var items: [OutlineItem] = []
        items.reserveCapacity(Int(max(n, 0)))
        for i in 0..<max(n, 0) {
            var it = lp_outline_item()
            lp_outline_item_init(&it)
            try check(lp_outline_get(o, i, &it))
            var a = lp_action()
            lp_action_init(&a)
            try check(lp_outline_action(o, i, &a))
            items.append(OutlineItem(
                title: string(it.title),
                depth: Int(it.depth),
                parent: optionalIndex(it.parent),
                page: a.kind == LP_ACTION_GOTO && a.page >= 0 ? Int(a.page) : nil,
                uri: a.kind == LP_ACTION_URI ? optionalString(a.uri) : nil,
                action: a.kind == LP_ACTION_NONE ? nil : Action(a),
                childCount: Int(it.child_count),
                open: flag(it.open), bold: flag(it.bold), italic: flag(it.italic),
                color: RGBColor(it.color)))
        }
        return items
    }

    // MARK: - Pages

    /// Loads (interprets) page `index`.
    /// - Parameters:
    ///   - annotations: the annotations drawn when rendering, among those the intent selects.
    ///   - text: collect the page's text for `Page.text()`.
    ///   - intent: what the page is loaded for: it selects the annotations drawn by their flags, and the
    ///     layer visibility of renders without `Layers`, of the page's text and of its images.
    ///   - progress: hears of `.contents` as the page's contents are interpreted.
    public func page(_ index: Int, annotations: AnnotationFilter = .all, text: Bool = true, intent: Intent = .view,
                     cancel: CancelToken? = nil, progress: ProgressHandler? = nil) throws -> Page {
        let d = try handle.get()
        let i = try cInt(index, "index")
        var out: OpaquePointer?
        try withCancel(cancel) { c in
            var o = lp_load_options()
            lp_load_options_init(&o)
            o.annotations = Int32(annotations.rawValue)
            o.text = text ? 1 : 0
            o.intent = Int32(intent.rawValue)
            o.cancel = c
            try withProgress(progress) { fn, user in
                o.progress = fn
                o.progress_user = user
                try check(lp_page_load(d, i, &o, &out))
            }
        }
        return try Page(out!)
    }

    // MARK: - Search and chunks

    /// Every match of `query` on pages `firstPage` through `lastPage` (nil: the last page), in page order,
    /// with the text around each (about `context` characters on each side). Spaces in the query match any run
    /// of white space, and a hyphen that breaks a word across lines is skipped.
    public func search(_ query: String, options: SearchOptions = SearchOptions(), firstPage: Int = 0,
                       lastPage: Int? = nil, context: Int = 30, cancel: CancelToken? = nil) throws -> [SearchHit] {
        let d = try handle.get()
        let first = try cInt(firstPage, "firstPage")
        let last = try cInt(lastPage ?? -1, "lastPage")
        let ctxChars = try cInt(context, "context")
        var opts = options.c
        let box = Collector<SearchHit>()
        try withCancel(cancel) { c in
            let status = withExtendedLifetime(box) {
                lp_document_search_snippets(d, query, &opts, first, last, ctxChars, { user, page, index, count, snippet, off, len in
                    let box = Unmanaged<Collector<SearchHit>>.fromOpaque(user!).takeUnretainedValue()
                    box.items.append(SearchHit(page: Int(page), matchIndex: Int(index), matchCount: Int(count),
                                               snippet: snippet.map { String(cString: $0) } ?? "",
                                               matchOffset: Int(off), matchLength: Int(len)))
                    return 0
                }, Unmanaged.passUnretained(box).toOpaque(), c)
            }
            try check(status)
        }
        return box.items
    }

    /// Every match of `query` on pages `firstPage` through `lastPage` (nil: the last page), in page order,
    /// without snippets (see `search` for matches with the text around them).
    public func searchMatches(_ query: String, options: SearchOptions = SearchOptions(), firstPage: Int = 0,
                              lastPage: Int? = nil, cancel: CancelToken? = nil) throws -> [SearchMatch] {
        let d = try handle.get()
        let first = try cInt(firstPage, "firstPage")
        let last = try cInt(lastPage ?? -1, "lastPage")
        var opts = options.c
        let box = Collector<SearchMatch>()
        try withCancel(cancel) { c in
            let status = withExtendedLifetime(box) {
                lp_document_search(d, query, &opts, first, last, { user, page, index, count in
                    let box = Unmanaged<Collector<SearchMatch>>.fromOpaque(user!).takeUnretainedValue()
                    box.items.append(SearchMatch(page: Int(page), characters: Int(index)..<Int(index + count)))
                    return 0
                }, Unmanaged.passUnretained(box).toOpaque(), c)
            }
            try check(status)
        }
        return box.items
    }

    /// The text of pages `firstPage` through `lastPage` (nil: to the end) in pieces for indexing, in reading
    /// order.
    public func chunks(options: ChunkOptions = ChunkOptions(), firstPage: Int = 0, lastPage: Int? = nil,
                       cancel: CancelToken? = nil) throws -> [Chunk] {
        let d = try handle.get()
        let first = try cInt(firstPage, "firstPage")
        let last = try cInt(lastPage ?? -1, "lastPage")
        var o = lp_chunk_options()
        lp_chunk_options_init(&o)
        o.mode = Int32(options.mode.rawValue)
        o.max_chars = try cInt(options.maxChars, "maxChars")
        o.markdown = options.markdown ? 1 : 0
        o.headers_footers = options.headersFooters ? 1 : 0
        let box = Collector<Chunk>()
        try withCancel(cancel) { c in
            let status = withExtendedLifetime(box) {
                lp_document_chunks(d, &o, first, last, { user, chunk in
                    let box = Unmanaged<Collector<Chunk>>.fromOpaque(user!).takeUnretainedValue()
                    guard let k = chunk?.pointee else { return 0 }
                    box.items.append(Chunk(
                        text: k.text.map { String(cString: $0) } ?? "",
                        headings: k.headings.map { String(cString: $0) } ?? "",
                        kind: k.kind >= 0 ? BlockKind(rawValue: Int(k.kind)) : nil,
                        level: Int(k.level), firstPage: Int(k.first_page), firstChar: Int(k.first_char),
                        lastPage: Int(k.last_page), endChar: Int(k.end_char), continued: flag(k.continued)))
                    return 0
                }, Unmanaged.passUnretained(box).toOpaque(), c)
            }
            try check(status)
        }
        return box.items
    }

    // MARK: - Tools for AI agents

    /// Runs the tool `name` of `Leyenda.toolsJSON()` with `arguments`, a JSON object (nil for none). A
    /// problem the model should hear about (a page out of range, a missing argument) comes back as a result
    /// with `isError`; an unknown tool or arguments that are not a JSON object throw. Calls on one document
    /// may run on several threads at once.
    public func callTool(_ name: String, arguments: String? = nil, cancel: CancelToken? = nil) throws -> ToolResult {
        let d = try handle.get()
        var out: OpaquePointer?
        try withCancel(cancel) { c in
            try check(withOptionalCString(arguments) { lp_tool_call(d, name, $0, c, &out) })
        }
        defer { lp_tool_result_close(out) }
        let text = lp_tool_result_text(out).map { String(cString: $0) } ?? ""
        var size = 0
        var mime: UnsafePointer<CChar>?
        let image: Data? = lp_tool_result_image(out, &size, &mime).map { Data(bytes: $0, count: size) }
        return ToolResult(text: text, isError: flag(lp_tool_result_is_error(out)), image: image,
                          mime: image != nil ? mime.map { String(cString: $0) } : nil)
    }
}

/// The read function of a document opened from a read source.
final class ReadSource {
    let read: (UInt64, UnsafeMutableRawBufferPointer) throws -> Int

    init(_ read: @escaping (UInt64, UnsafeMutableRawBufferPointer) throws -> Int) {
        self.read = read
    }
}

/// Collects values from a C callback.
final class Collector<T> {
    var items: [T] = []
}

func withOptionalCString<R>(_ s: String?, _ body: (UnsafePointer<CChar>?) throws -> R) rethrows -> R {
    guard let s else { return try body(nil) }
    return try s.withCString { try body($0) }
}
