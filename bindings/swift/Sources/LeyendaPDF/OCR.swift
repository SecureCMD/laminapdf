// SPDX-FileCopyrightText: 2026 SECURE CODE METADYNAMICS SL
// SPDX-License-Identifier: MIT
//
// OCR: an invisible text layer on scanned pages, from a recogniser the app provides.
import CLeyendaPDF
import Foundation
#if canImport(Vision)
import Vision
#endif

/// A word a `TextRecognizer` found in an image.
public struct OCRWord: Sendable, Equatable {
    public var text: String
    /// Where it lies, in image pixels from the top left, y down, corners along the text's direction: (x0, y0) top
    /// left, (x1, y1) top right, (x2, y2) bottom right, (x3, y3) bottom left.
    public var quad: Quad
    /// 0-1; nil when the recogniser does not say.
    public var confidence: Float?

    public init(text: String, quad: Quad, confidence: Float? = nil) {
        self.text = text
        self.quad = quad
        self.confidence = confidence
    }
}

/// Finds the words in an image of a page, for `Document.ocr`. Called on the thread that called `Document.ocr`, one
/// page after another.
public protocol TextRecognizer {
    /// Recorded with the text layer, for example "Apple Vision"; must not be empty.
    var name: String { get }
    /// Recorded with the text layer.
    var version: String? { get }
    /// The same image always gives the same words; recorded with the text layer.
    var deterministic: Bool { get }
    /// The words in `image` (straight alpha, opaque). `languages` as `Document.ocr` was given them; `cancel` is the
    /// token `Document.ocr` was given. What it throws, `Document.ocr` throws.
    func recognize(_ image: Bitmap, languages: String?, cancel: CancelToken?) throws -> [OCRWord]
}

extension TextRecognizer {
    public var version: String? { nil }
    public var deterministic: Bool { false }
}

/// Which pages `Document.ocr` recognises.
public enum OCRPages: Int32, Sendable {
    /// Scanned pages without text of their own, and pages recognised before.
    case scans = 0
    /// Any page without text of its own.
    case noText = 1
    /// Every page.
    case all = 2
}

/// The provenance of a page's text layer from `Document.ocr`.
public struct OCRInfo: Sendable, Equatable {
    public var provider: String
    public var version: String
    public var languages: String
    /// A PDF date.
    public var date: String
    public var deterministic: Bool
    public var words: Int
}

private final class RecognizerBox {
    let recognizer: TextRecognizer
    let cancel: CancelToken?
    var error: Error?
    init(_ recognizer: TextRecognizer, _ cancel: CancelToken?) {
        self.recognizer = recognizer
        self.cancel = cancel
    }
}

private func fixedString<T>(_ value: T) -> String {
    withUnsafeBytes(of: value) { raw in
        String(decoding: raw.prefix { $0 != 0 }, as: UTF8.self)
    }
}

extension Document {
    /// Recognises `count` pages from `first` with `recognizer` and writes the words it finds as invisible text over
    /// each page: search, selection, copy and text extraction then work as on any page. The layer carries its
    /// provenance (`ocrInfo`) and is replaced when the page is recognised again. Each page is one undo step;
    /// `save` writes the layers as an incremental update. Returns the pages that got a layer.
    /// - Parameters:
    ///   - resolution: pixels per page unit of the images (72 to 600 dpi).
    ///   - languages: passed to the recogniser, for example "es,en".
    ///   - clean: the images in the clean scan look, black and white and level.
    ///   - minConfidence: words below are left out.
    ///   - cancel: pages done stay done.
    @discardableResult
    public func ocr(first: Int, count: Int, recognizer: TextRecognizer, resolution: Double = 300.0 / 72,
                    languages: String? = nil, pages: OCRPages = .scans, clean: Bool = true, minConfidence: Float = 0,
                    cancel: CancelToken? = nil) throws -> Int {
        let d = try handle.get()
        let f = try cInt(first, "first"), n = try cInt(count, "count")
        let box = RecognizerBox(recognizer, cancel)
        var done: Int32 = 0
        let status = try withExtendedLifetime(box) { () throws -> lp_status in
            try withCancel(cancel) { c in
                recognizer.name.withCString { name in
                    withOptionalCString(recognizer.version) { version in
                        withOptionalCString(languages) { langs in
                            var p = lp_ocr_provider()
                            lp_ocr_provider_init(&p)
                            p.name = name
                            p.version = version
                            p.deterministic = recognizer.deterministic ? 1 : 0
                            p.user = Unmanaged.passUnretained(box).toOpaque()
                            p.recognise = { user, image, langs, sink, _ in
                                let box = Unmanaged<RecognizerBox>.fromOpaque(user!).takeUnretainedValue()
                                return recognise(box, image!.pointee, langs.map { String(cString: $0) }, sink)
                            }
                            var o = lp_ocr_options()
                            lp_ocr_options_init(&o)
                            o.resolution = resolution
                            o.languages = langs
                            o.pages = Int32(pages.rawValue)
                            o.clean = clean ? 1 : 0
                            o.min_confidence = minConfidence
                            o.cancel = c
                            return lp_document_ocr(d, f, n, &p, &o, &done)
                        }
                    }
                }
            }
        }
        if let error = box.error { throw error }
        try check(status)
        return Int(done)
    }

    /// The provenance of page `page`'s text layer from `ocr`; nil when it has none.
    public func ocrInfo(_ page: Int) throws -> OCRInfo? {
        var i = lp_ocr_info()
        lp_ocr_info_init(&i)
        try check(lp_document_ocr_info(try handle.get(), try cInt(page, "page"), &i))
        guard i.present != 0 else { return nil }
        return OCRInfo(provider: fixedString(i.provider), version: fixedString(i.version),
                       languages: fixedString(i.languages), date: fixedString(i.date),
                       deterministic: i.deterministic != 0, words: Int(i.words))
    }

    /// Removes page `page`'s text layer from `ocr`, one undo step; nothing when it has none.
    public func removeOCR(_ page: Int) throws {
        try check(lp_document_remove_ocr(try handle.get(), try cInt(page, "page")))
    }
}

private func recognise(_ box: RecognizerBox, _ image: lp_bitmap, _ languages: String?,
                       _ sink: OpaquePointer?) -> lp_status {
    let w = Int(image.width), h = Int(image.height), stride = image.stride
    var pixels = Data(count: w * h * 4)
    pixels.withUnsafeMutableBytes { dst in
        let src = UnsafeRawPointer(image.pixels!)
        for y in 0..<h { (dst.baseAddress! + y * w * 4).copyMemory(from: src + y * stride, byteCount: w * 4) }
    }
    do {
        let words = try box.recognizer.recognize(Bitmap(width: w, height: h, pixels: pixels),
                                                 languages: languages, cancel: box.cancel)
        for word in words {
            var c = lp_ocr_word()
            lp_ocr_word_init(&c)
            let q = word.quad
            c.quad = (q.x0, q.y0, q.x1, q.y1, q.x2, q.y2, q.x3, q.y3)
            c.confidence = word.confidence ?? -1
            try word.text.withCString { text in
                c.text = text
                try check(lp_ocr_sink_add_word(sink, &c))
            }
        }
        return LP_OK
    } catch {
        box.error = error
        if let e = error as? LeyendaError, e.status == .cancelled { return LP_ERR_CANCELLED }
        return LP_ERR_IO
    }
}

#if canImport(Vision)
/// A `TextRecognizer` over the system's text recognition (Vision), at its accurate level with language correction.
/// `languages` from `Document.ocr`, separated by commas, become the recognition languages.
public final class VisionRecognizer: TextRecognizer {
    public let name = "Apple Vision"
    public let version: String? = ProcessInfo.processInfo.operatingSystemVersionString
    public let deterministic = false

    public init() {}

    public func recognize(_ image: Bitmap, languages: String?, cancel: CancelToken?) throws -> [OCRWord] {
        guard let cg = image.cgImage else { throw argumentError("image not drawable") }
        let request = VNRecognizeTextRequest()
        request.recognitionLevel = .accurate
        request.usesLanguageCorrection = true
        if let languages {
            let list = languages.split(separator: ",").map { $0.trimmingCharacters(in: .whitespaces) }
                .filter { !$0.isEmpty }
            if !list.isEmpty { request.recognitionLanguages = list }
        }
        try VNImageRequestHandler(cgImage: cg, orientation: .up, options: [:]).perform([request])
        let w = Double(image.width), h = Double(image.height)
        // normalised, origin at the bottom left, to pixels from the top left
        func px(_ p: CGPoint) -> (Double, Double) { (Double(p.x) * w, (1 - Double(p.y)) * h) }
        func quad(_ r: VNRectangleObservation) -> Quad {
            let (x0, y0) = px(r.topLeft), (x1, y1) = px(r.topRight)
            let (x2, y2) = px(r.bottomRight), (x3, y3) = px(r.bottomLeft)
            return Quad(x0: x0, y0: y0, x1: x1, y1: y1, x2: x2, y2: y2, x3: x3, y3: y3)
        }
        var words: [OCRWord] = []
        for line in request.results ?? [] {
            guard let candidate = line.topCandidates(1).first else { continue }
            let s = candidate.string
            var i = s.startIndex
            while i < s.endIndex {
                guard let start = s[i...].firstIndex(where: { !$0.isWhitespace }) else { break }
                let end = s[start...].firstIndex(where: { $0.isWhitespace }) ?? s.endIndex
                let range = start..<end
                let box = ((try? candidate.boundingBox(for: range)) ?? nil) ?? line
                words.append(OCRWord(text: String(s[range]), quad: quad(box), confidence: candidate.confidence))
                i = end
            }
        }
        return words
    }
}
#endif
