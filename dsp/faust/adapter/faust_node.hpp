#pragma once
// Adapter: Faust-generated DSP class -> sonoforge::IDspNode + NodeDescriptor.
//
// * Sliders / num-entries become float parameters (label = parameter id).
// * Buttons become event input ports (label = port id); a trigger sets the
//   button zone to 1 for exactly one sample, then back to 0.
// * Faust inputs/outputs become mono audio ports: a single port is named
//   "audio_in" / "audio_out" (or "excitation_in" when the Faust program
//   declares `sonoforge_input "excitation_in"`), otherwise "in_N"/"out_N".
//
// Zones are resolved in prepare(); process() never performs string lookups.
// The project registry remains authoritative: the descriptor is built once at
// start-up from the Faust UI metadata, then frozen.

#include <algorithm>
#include <array>
#include <memory>
#include <string>
#include <vector>

#include "faust_base.hpp"
#include "sonoforge/registry.hpp"

namespace sonoforge::faust {

struct UiItem {
    std::string label;
    FAUSTFLOAT* zone = nullptr;
    bool button = false;
    double init = 0, min = 0, max = 1, step = 0;
};

class CollectUI final : public UI {
public:
    std::vector<UiItem> items;
    void addButton(const char* label, FAUSTFLOAT* zone) override { items.push_back({label, zone, true}); }
    void addCheckButton(const char* label, FAUSTFLOAT* zone) override { items.push_back({label, zone, true}); }
    void addVerticalSlider(const char* l, FAUSTFLOAT* z, FAUSTFLOAT i, FAUSTFLOAT mn, FAUSTFLOAT mx,
                           FAUSTFLOAT s) override {
        items.push_back({l, z, false, i, mn, mx, s});
    }
    void addHorizontalSlider(const char* l, FAUSTFLOAT* z, FAUSTFLOAT i, FAUSTFLOAT mn, FAUSTFLOAT mx,
                             FAUSTFLOAT s) override {
        items.push_back({l, z, false, i, mn, mx, s});
    }
    void addNumEntry(const char* l, FAUSTFLOAT* z, FAUSTFLOAT i, FAUSTFLOAT mn, FAUSTFLOAT mx,
                     FAUSTFLOAT s) override {
        items.push_back({l, z, false, i, mn, mx, s});
    }
};

class CollectMeta final : public Meta {
public:
    std::vector<std::pair<std::string, std::string>> entries;
    void declare(const char* key, const char* value) override { entries.emplace_back(key, value); }
    std::string get(const std::string& key) const {
        for (const auto& [k, v] : entries) {
            if (k == key) return v;
        }
        return {};
    }
};

inline constexpr int kMaxFaustChannels = 16;

template <typename FaustClass>
class FaustNode final : public IDspNode {
public:
    FaustNode() : dsp_(std::make_unique<FaustClass>()) {}

    void set_initial_parameter(uint32_t index, double value) override {
        if (index >= initial_.size()) initial_.resize(index + 1, 0.0);
        initial_[index] = value;
    }

    bool prepare(double sample_rate, uint32_t /*max_block_frames*/) override {
        dsp_->init(static_cast<int>(sample_rate));
        CollectUI ui;
        dsp_->buildUserInterface(&ui);
        param_zones_.clear();
        trigger_zones_.clear();
        for (const auto& item : ui.items) {
            if (item.button) trigger_zones_.push_back(item.zone);
            else param_zones_.push_back(item.zone);
        }
        if (initial_.size() < param_zones_.size()) initial_.resize(param_zones_.size(), 0.0);
        num_inputs_ = std::min(dsp_->getNumInputs(), kMaxFaustChannels);
        num_outputs_ = std::min(dsp_->getNumOutputs(), kMaxFaustChannels);
        reset();
        return true;
    }

    void reset() noexcept override {
        dsp_->instanceClear();
        for (size_t i = 0; i < param_zones_.size(); ++i) *param_zones_[i] = static_cast<FAUSTFLOAT>(initial_[i]);
        for (auto* z : trigger_zones_) *z = 0;
    }

    void process(const ProcessContext& ctx, const NodeIO& io) noexcept override {
        const auto& pe = ctx.parameter_events;
        const auto& te = ctx.trigger_events;
        size_t pi = 0, ti = 0;
        uint32_t pos = 0;
        while (pos < ctx.frame_count) {
            while (pi < pe.size() && pe[pi].frame_offset <= pos) {
                const auto& e = pe[pi++];
                if (e.parameter_index < param_zones_.size()) *param_zones_[e.parameter_index] = e.value;
            }
            bool fired = false;
            while (ti < te.size() && te[ti].frame_offset <= pos) {
                const auto& e = te[ti++];
                if (e.event_port_index < trigger_zones_.size()) {
                    *trigger_zones_[e.event_port_index] = 1;
                    fired = true;
                }
            }
            uint32_t next = ctx.frame_count;
            if (fired) next = pos + 1;  // hold the button for exactly one sample
            if (pi < pe.size()) next = std::min(next, pe[pi].frame_offset);
            if (ti < te.size()) next = std::min(next, te[ti].frame_offset);
            next = std::clamp(next, pos + 1, ctx.frame_count);
            compute(io, pos, next - pos);
            if (fired) {
                for (auto* z : trigger_zones_) *z = 0;
            }
            pos = next;
        }
    }

private:
    void compute(const NodeIO& io, uint32_t offset, uint32_t count) noexcept {
        std::array<FAUSTFLOAT*, kMaxFaustChannels> in{};
        std::array<FAUSTFLOAT*, kMaxFaustChannels> out{};
        int c = 0;
        for (const auto& view : io.audio_inputs) {
            for (uint32_t ch = 0; ch < view.channel_count && c < num_inputs_; ++ch) {
                in[static_cast<size_t>(c++)] = const_cast<FAUSTFLOAT*>(view.channels[ch]) + offset;
            }
        }
        c = 0;
        for (const auto& view : io.audio_outputs) {
            for (uint32_t ch = 0; ch < view.channel_count && c < num_outputs_; ++ch) {
                out[static_cast<size_t>(c++)] = view.channels[ch] + offset;
            }
        }
        dsp_->compute(static_cast<int>(count), in.data(), out.data());
    }

    std::unique_ptr<FaustClass> dsp_;
    std::vector<double> initial_;
    std::vector<FAUSTFLOAT*> param_zones_;
    std::vector<FAUSTFLOAT*> trigger_zones_;
    int num_inputs_ = 0;
    int num_outputs_ = 0;
};

// Builds a NodeDescriptor from the Faust program's UI and metadata.
template <typename FaustClass>
NodeDescriptor make_faust_descriptor(const std::string& type, int node_version) {
    FaustClass probe;
    probe.init(48000);
    CollectUI ui;
    probe.buildUserInterface(&ui);
    CollectMeta meta;
    probe.metadata(&meta);

    NodeDescriptor d;
    d.type = type;
    d.node_version = node_version;
    d.label = type;
    d.category = meta.get("sonoforge_category").empty() ? "faust" : meta.get("sonoforge_category");
    d.description = meta.get("sonoforge_description");
    d.backend = "faust";

    for (const auto& item : ui.items) {
        if (!item.button) continue;
        d.ports.push_back(PortDescriptor{item.label, PortKind::Event, 0, true, false, {}});
    }
    const int ni = probe.getNumInputs();
    const int no = probe.getNumOutputs();
    const std::string input_name = meta.get("sonoforge_input").empty() ? "audio_in" : meta.get("sonoforge_input");
    for (int i = 0; i < ni; ++i) {
        d.ports.push_back(PortDescriptor{ni == 1 ? input_name : "in_" + std::to_string(i + 1), PortKind::Audio, 1,
                                         true, false, {}});
    }
    for (int i = 0; i < no; ++i) {
        d.ports.push_back(PortDescriptor{no == 1 ? "audio_out" : "out_" + std::to_string(i + 1), PortKind::Audio, 1,
                                         false, false, {}});
    }
    for (const auto& item : ui.items) {
        if (item.button) continue;
        ParameterDescriptor p;
        p.id = item.label;
        p.label = item.label;
        p.type = ParameterType::Float;
        p.default_value = item.init;
        p.min_value = item.min;
        p.max_value = item.max;
        p.step = item.step;
        p.update_rate = UpdateRate::Block;
        p.automatable = true;
        d.parameters.push_back(std::move(p));
    }
    d.factory = [](const NodeCreateContext&) { return std::make_unique<FaustNode<FaustClass>>(); };
    return d;
}

}  // namespace sonoforge::faust
