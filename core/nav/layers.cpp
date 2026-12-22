// SPDX-FileCopyrightText: 2026 SECURE CODE METADYNAMICS SL
// SPDX-License-Identifier: MIT
#include "nav/layers.h"

#include <algorithm>
#include <unordered_set>

#include "nav/nav.h"
#include "syntax/document.h"

namespace leyenda {

namespace {

constexpr size_t kMaxLayers = 1 << 16;
constexpr size_t kMaxRows = 1 << 16;
constexpr int kMaxOrderDepth = 32;

}  // namespace

Layers::Layers(Document& doc) {
    const Dict* cat = doc.catalog();
    const Obj* ocpo = cat ? cat->get("OCProperties") : nullptr;
    const Dict* ocp = ocpo ? doc.dictOf(*ocpo) : nullptr;
    if (!ocp) return;

    auto addLayer = [&](const Obj& ref) -> int {
        if (ref.t != ObjType::Ref) return -1;
        auto it = index_.find(ref.ref.num);
        if (it != index_.end()) return it->second;
        if (layers_.size() >= kMaxLayers) return -1;
        const Dict* g = doc.dictOf(ref);
        if (!g) return -1;
        Layer l;
        l.num = ref.ref.num;
        if (const Obj* n = g->get("Name")) l.name = textString(doc.resolve(*n));
        l.on = !doc.ocgHidden(l.num, kIntentView);
        const int i = int(layers_.size());
        layers_.push_back(std::move(l));
        index_.emplace(ref.ref.num, i);
        return i;
    };
    auto array = [&](const Dict* d, const char* key) -> const Array* {
        const Obj* o = d ? d->get(key) : nullptr;
        const Obj v = o ? doc.resolve(*o) : Obj();
        return v.t == ObjType::Arr ? v.a : nullptr;
    };
    auto layerList = [&](const Array* a) {
        std::vector<int> out;
        if (a)
            for (const Obj& e : a->v)
                if (e.t == ObjType::Ref)
                    if (auto it = index_.find(e.ref.num); it != index_.end()) out.push_back(it->second);
        return out;
    };

    if (const Array* ocgs = array(ocp, "OCGs"))
        for (const Obj& e : ocgs->v) addLayer(e);

    const Obj* dob = ocp->get("D");
    const Dict* d = dob ? doc.dictOf(*dob) : nullptr;

    // The panel: /Order of the default configuration, else every group in /OCGs order.
    if (const Array* order = array(d, "Order")) {
        std::unordered_set<const Array*> seen;
        struct Walk {
            const Array* a;
            size_t i;
            int depth;
        };
        std::vector<Walk> stack{{order, 0, 0}};
        seen.insert(order);
        while (!stack.empty() && rows_.size() < kMaxRows) {
            Walk& w = stack.back();
            if (w.i >= w.a->v.size()) {
                stack.pop_back();
                continue;
            }
            const Obj& e = w.a->v[w.i++];
            const int depth = w.depth;
            const Obj v = doc.resolve(e);
            if (v.t == ObjType::Arr) {
                if (depth >= kMaxOrderDepth || !seen.insert(v.a).second || v.a->v.empty()) continue;
                const Obj first = doc.resolve(v.a->v[0]);
                if (first.t == ObjType::Str || first.t == ObjType::HexStr) {  // a labelled collection
                    Row r;
                    r.label = textString(first);
                    r.depth = depth;
                    rows_.push_back(std::move(r));
                    stack.push_back({v.a, 1, depth + 1});
                } else {  // the children of the group before it
                    stack.push_back({v.a, 0, depth + 1});
                }
            } else if (e.t == ObjType::Ref) {
                const int li = addLayer(e);
                if (li >= 0) rows_.push_back({li, {}, depth});
            }
        }
    } else {
        for (int i = 0; i < int(layers_.size()); ++i) rows_.push_back({i, {}, 0});
    }

    for (int li : layerList(array(d, "Locked"))) layers_[size_t(li)].locked = true;
    if (const Array* rb = array(d, "RBGroups"))
        for (const Obj& e : rb->v) {
            const Obj g = doc.resolve(e);
            if (g.t == ObjType::Arr && radio_.size() < kMaxRows) {
                std::vector<int> grp = layerList(g.a);
                if (grp.size() > 1) radio_.push_back(std::move(grp));
            }
        }

    std::vector<std::pair<uint32_t, bool>> states;
    for (int intent = 0; intent < 3; ++intent) {
        initial_[intent].resize(layers_.size());
        for (size_t i = 0; i < layers_.size(); ++i) initial_[intent][i] = !doc.ocgHidden(layers_[i].num, intent);
    }

    if (const Array* cfgs = array(ocp, "Configs"))
        for (const Obj& e : cfgs->v) {
            if (configs_.size() >= kMaxRows) break;
            const Dict* c = doc.dictOf(e);
            if (!c) continue;
            Config cf;
            if (const Obj* n = c->get("Name")) cf.name = textString(doc.resolve(*n));
            if (const Obj* b = c->get("BaseState")) {
                const Obj bv = doc.resolve(*b);
                if (bv.isName("OFF")) cf.base = Config::Off;
                else if (bv.isName("Unchanged")) cf.base = Config::Unchanged;
            }
            cf.on = layerList(array(c, "ON"));
            cf.off = layerList(array(c, "OFF"));
            for (int intent = 0; intent < 3; ++intent) {
                states.clear();
                doc.autoStates(c, intent, states);
                for (const auto& [num, on] : states)
                    if (auto it = index_.find(num); it != index_.end())
                        cf.autoStates[intent].emplace_back(it->second, on);
            }
            configs_.push_back(std::move(cf));
        }
}

int Layers::indexOf(uint32_t num) const {
    auto it = index_.find(num);
    return it == index_.end() ? -1 : it->second;
}

std::vector<uint8_t> Layers::defaults(int intent) const {
    if (intent < 0 || intent > 2) intent = kIntentView;
    std::vector<uint8_t> s = initial_[intent];
    s.resize(layers_.size(), 1);
    return s;
}

void Layers::apply(int config, std::vector<uint8_t>& state, int intent) const {
    state.resize(layers_.size(), 1);
    if (config < 0 || size_t(config) >= configs_.size()) {
        state = defaults(intent);
        return;
    }
    const Config& c = configs_[size_t(config)];
    if (c.base != Config::Unchanged) std::fill(state.begin(), state.end(), uint8_t(c.base == Config::On));
    for (int i : c.on) state[size_t(i)] = 1;
    for (int i : c.off) state[size_t(i)] = 0;
    if (intent >= 0 && intent < 3)
        for (const auto& [i, on] : c.autoStates[intent]) state[size_t(i)] = on;
}

void Layers::set(int layer, bool on, std::vector<uint8_t>& state) const {
    state.resize(layers_.size(), 1);
    if (layer < 0 || size_t(layer) >= layers_.size()) return;
    if (on)
        for (const auto& g : radio_)
            if (std::find(g.begin(), g.end(), layer) != g.end())
                for (int k : g) state[size_t(k)] = 0;
    state[size_t(layer)] = on;
}

}  // namespace leyenda
