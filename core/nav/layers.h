// SPDX-FileCopyrightText: 2026 SECURE CODE METADYNAMICS SL
// SPDX-License-Identifier: MIT
// Optional content of a document (ISO 32000-2 8.11.4): its groups, the configurations that set their
// visibility, and the order in which a viewer presents them.
#pragma once
#include <cstdint>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

#include "syntax/object.h"

namespace leyenda {

class Document;

class Layers {
public:
    struct Layer {
        uint32_t num = 0;  // object number of the group
        std::string name;
        bool on = true;    // in the default configuration, with the automatic states for viewing
        bool locked = false;
    };
    struct Row {           // a line of the layer panel
        int layer = -1;    // index into layers(), or -1 for a label
        std::string label;
        int depth = 0;
    };
    struct Config {
        std::string name;
        enum Base : uint8_t { On, Off, Unchanged } base = On;
        std::vector<int> on, off;  // layer indices
        std::vector<std::pair<int, bool>> autoStates[3];  // per intent: (layer index, on), in order
    };

    explicit Layers(Document& doc);
    const std::vector<Layer>& layers() const { return layers_; }
    const std::vector<Row>& rows() const { return rows_; }
    const std::vector<Config>& configs() const { return configs_; }
    int indexOf(uint32_t num) const;
    // Visibility per layer in the default configuration, with the automatic states for 'intent'
    // (RenderIntent) applied.
    std::vector<uint8_t> defaults(int intent = 0) const;
    // Applies a configuration to 'state' (per layer), with its automatic states for 'intent'; a configuration
    // out of range gives defaults(intent).
    void apply(int config, std::vector<uint8_t>& state, int intent = 0) const;
    // Turns a layer on or off; turning one on turns off the others of its radio-button groups.
    void set(int layer, bool on, std::vector<uint8_t>& state) const;

private:
    std::vector<Layer> layers_;
    std::vector<uint8_t> initial_[3];  // per intent: defaults()
    std::vector<Row> rows_;
    std::vector<Config> configs_;
    std::vector<std::vector<int>> radio_;
    std::unordered_map<uint32_t, int> index_;
};

}  // namespace leyenda
