// Utility nodes: sf.utility.mix, sf.utility.mono_to_stereo, sf.io.output.

#include <cmath>

#include "native_nodes.hpp"
#include "node_base.hpp"

namespace sonoforge::dsp {
namespace {

// ---- sf.utility.mix ---------------------------------------------------------
// The execution plan sums every connection into `audio_in` (multi_input); this
// node applies the gain.
class MixNode final : public SegmentedNode {
public:
    MixNode() : SegmentedNode(1) {}

protected:
    bool on_prepare() override {
        gain_.configure(sample_rate(), 10.0);
        return true;
    }
    void on_reset() noexcept override { gain_.reset(db_to_gain(param(0))); }
    void on_parameter(uint32_t, double value) noexcept override { gain_.set_target(db_to_gain(value)); }
    void render(const NodeIO& io, uint32_t offset, uint32_t count) noexcept override {
        const float* in = input_channel(io, 0, 0);
        float* out = output_channel(io, 0, 0);
        if (out == nullptr) return;
        for (uint32_t i = 0; i < count; ++i) {
            const double x = in != nullptr ? static_cast<double>(in[offset + i]) : 0.0;
            out[offset + i] = static_cast<float>(x * gain_.next());
        }
    }

private:
    LinearSmoother gain_;
};

// ---- sf.utility.mono_to_stereo -------------------------------------------------
class MonoToStereo final : public SegmentedNode {
public:
    MonoToStereo() : SegmentedNode(1) {}

protected:
    bool on_prepare() override {
        pan_.configure(sample_rate(), 10.0);
        return true;
    }
    void on_reset() noexcept override { pan_.reset(param(0)); }
    void on_parameter(uint32_t, double value) noexcept override { pan_.set_target(value); }
    void render(const NodeIO& io, uint32_t offset, uint32_t count) noexcept override {
        const float* in = input_channel(io, 0, 0);
        float* left = output_channel(io, 0, 0);
        float* right = output_channel(io, 0, 1);
        if (left == nullptr || right == nullptr) return;
        for (uint32_t i = 0; i < count; ++i) {
            const double x = in != nullptr ? static_cast<double>(in[offset + i]) : 0.0;
            const double angle = (pan_.next() + 1.0) * kPi / 4.0;  // constant power
            left[offset + i] = static_cast<float>(x * std::cos(angle));
            right[offset + i] = static_cast<float>(x * std::sin(angle));
        }
    }

private:
    LinearSmoother pan_;
};

// ---- sf.io.output -----------------------------------------------------------
// The execution plan hands this node the master buffer as its (undeclared)
// output; it copies its input there with the output gain applied.
class OutputNode final : public SegmentedNode {
public:
    OutputNode() : SegmentedNode(1) {}

protected:
    bool on_prepare() override {
        gain_.configure(sample_rate(), 10.0);
        return true;
    }
    void on_reset() noexcept override { gain_.reset(db_to_gain(param(0))); }
    void on_parameter(uint32_t, double value) noexcept override { gain_.set_target(db_to_gain(value)); }
    void render(const NodeIO& io, uint32_t offset, uint32_t count) noexcept override {
        if (io.audio_outputs.empty() || io.audio_inputs.empty()) return;
        const auto& in = io.audio_inputs[0];
        const auto& out = io.audio_outputs[0];
        const uint32_t channels = std::min(in.channel_count, out.channel_count);
        // Gain smoother must advance once per frame, shared by all channels.
        for (uint32_t i = 0; i < count; ++i) {
            const double g = gain_.next();
            for (uint32_t c = 0; c < channels; ++c) {
                out.channels[c][offset + i] = static_cast<float>(static_cast<double>(in.channels[c][offset + i]) * g);
            }
        }
    }

private:
    LinearSmoother gain_;
};

}  // namespace

NodeDescriptor make_mix_descriptor() {
    NodeDescriptor d;
    d.type = "sf.utility.mix";
    d.node_version = 1;
    d.label = "Mix";
    d.category = "utility";
    d.description = "Sums every connected mono signal and applies a gain.";
    d.ports = {audio_in("audio_in", 1, true, "Accepts multiple connections (summed)"), audio_out("audio_out", 1)};
    d.parameters = {float_param("gain_db", "Gain", "dB", 0.0, -96.0, 24.0, "linear", 10.0, UpdateRate::Sample)};
    d.factory = [](const NodeCreateContext&) { return std::make_unique<MixNode>(); };
    return d;
}

NodeDescriptor make_mono_to_stereo_descriptor() {
    NodeDescriptor d;
    d.type = "sf.utility.mono_to_stereo";
    d.node_version = 1;
    d.label = "Mono to Stereo";
    d.category = "utility";
    d.description = "Explicit 1 -> 2 channel conversion with constant-power panning.";
    d.ports = {audio_in("audio_in", 1), audio_out("audio_out", 2)};
    d.parameters = {float_param("pan", "Pan", "normalized", 0.0, -1.0, 1.0, "linear", 10.0, UpdateRate::Sample,
                                "-1 = left, 0 = centre, 1 = right")};
    d.factory = [](const NodeCreateContext&) { return std::make_unique<MonoToStereo>(); };
    return d;
}

NodeDescriptor make_output_descriptor() {
    NodeDescriptor d;
    d.type = "sf.io.output";
    d.node_version = 1;
    d.label = "Output";
    d.category = "io";
    d.description = "Main output. Channel count follows audio.output_channels.";
    d.ports = {audio_in("audio_in", kProjectChannels)};
    d.parameters = {float_param("gain_db", "Output gain", "dB", 0.0, -96.0, 24.0, "linear", 10.0, UpdateRate::Sample)};
    d.factory = [](const NodeCreateContext&) { return std::make_unique<OutputNode>(); };
    return d;
}

}  // namespace sonoforge::dsp
