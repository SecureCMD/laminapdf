// SPDX-FileCopyrightText: 2026 SECURE CODE METADYNAMICS SL
// SPDX-License-Identifier: MIT
//
// Layers (optional content) and their visibility.
import CLeyendaPDF
import Foundation

/// The document's layers with a visibility state of their own, initially that of `Intent.view`. Pass it to
/// `Page.render` to render with that state; the pages need not be loaded again. A layers object may be changed
/// while pages render with it: each render uses the state it finds when it starts. It stays valid after the
/// document is closed, and is released by `close()` or when it is deinitialised.
public final class Layers: @unchecked Sendable {
    let handle: Handle

    init(_ pointer: OpaquePointer) {
        handle = Handle(pointer, kind: "layers") { lp_layers_close($0) }
    }

    /// Releases the layers now. They must not be in use by a running render.
    public func close() { handle.close() }

    /// The number of layers.
    public var count: Int {
        get throws { Int(lp_layers_count(try handle.get())) }
    }

    /// Layer `index` in the current state.
    public func layer(_ index: Int) throws -> Layer {
        var l = lp_layer()
        lp_layer_init(&l)
        try check(lp_layers_get(try handle.get(), try cInt(index, "index"), &l))
        return Layer(name: string(l.name), visible: flag(l.visible), locked: flag(l.locked))
    }

    /// Every layer in the current state.
    public func layers() throws -> [Layer] {
        try (0..<count).map { try layer($0) }
    }

    /// Shows or hides layer `index`. Showing a layer hides the others of its radio-button groups.
    public func setVisible(_ index: Int, _ visible: Bool) throws {
        try check(lp_layers_set_visible(try handle.get(), try cInt(index, "index"), visible ? 1 : 0))
    }

    /// The layer panel as the document presents it: layers and labels, nested.
    public func rows() throws -> [LayerRow] {
        let p = try handle.get()
        let n = lp_layers_row_count(p)
        var out: [LayerRow] = []
        for i in 0..<max(n, 0) {
            var r = lp_layer_row()
            lp_layer_row_init(&r)
            try check(lp_layers_get_row(p, i, &r))
            out.append(LayerRow(layer: optionalIndex(r.layer), label: optionalString(r.label), depth: Int(r.depth)))
        }
        return out
    }

    /// The names of the alternate configurations the document defines (e.g. "Print", "Night").
    public func configurations() throws -> [String] {
        let p = try handle.get()
        return (0..<max(lp_layers_config_count(p), 0)).map { string(lp_layers_config_name(p, $0)) }
    }

    /// Sets the state to configuration `index` of `configurations()`, or to the default configuration for
    /// nil, with its automatic states for the object's intent.
    public func applyConfiguration(_ index: Int?) throws {
        try check(lp_layers_apply_config(try handle.get(), try cInt(index ?? -1, "index")))
    }

    /// Sets the object's intent (initially `.view`) and the state to the default configuration with the
    /// automatic states for the intent's event. Layers may be changed afterwards as before.
    public func apply(intent: Intent) throws {
        try check(lp_layers_apply_intent(try handle.get(), Int32(intent.rawValue)))
    }
}

extension Document {
    /// The document's layers with a visibility state of their own; empty when it has none.
    public func layers() throws -> Layers {
        var out: OpaquePointer?
        try check(lp_document_layers(try handle.get(), &out))
        return Layers(out!)
    }
}
