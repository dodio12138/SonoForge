// Continuous sources: sf.source.sine (pipeline test node) and sf.source.noise.

#include <cmath>

#include "native_nodes.hpp"
#include "node_base.hpp"
#include "slow_noise.hpp"
#include "sonoforge/random.hpp"

namespace sonoforge::dsp {
namespace {

// ---- sf.source.sine ---------------------------------------------------------

class SineNode final : public SegmentedNode {
public:
    enum Param : uint32_t { kFrequency, kGain, kParamCount };
    SineNode() : SegmentedNode(kParamCount) {}

protected:
    bool on_prepare() override {
        freq_.configure(sample_rate(), 5.0);
        gain_.configure(sample_rate(), 10.0);
        return true;
    }
    void on_reset() noexcept override {
        phase_ = 0.0;
        freq_.reset(param(kFrequency));
        gain_.reset(param(kGain));
    }
    void on_parameter(uint32_t index, double value) noexcept override {
        if (index == kFrequency) freq_.set_target(value);
        else if (index == kGain) gain_.set_target(value);
    }
    void render(const NodeIO& io, uint32_t offset, uint32_t count) noexcept override {
        float* out = output_channel(io, 0, 0);
        if (out == nullptr) return;
        const double inv_sr = 1.0 / sample_rate();
        for (uint32_t i = 0; i < count; ++i) {
            out[offset + i] = static_cast<float>(gain_.next() * std::sin(kTwoPi * phase_));
            phase_ += freq_.next() * inv_sr;
            phase_ -= std::floor(phase_);
        }
    }

private:
    double phase_ = 0.0;
    LinearSmoother freq_, gain_;
};

void validate_sine(const NodeDescriptor&, const ResolvedParameterValues& p, const NodeValidationContext& ctx,
                   Diagnostics& diags) {
    if (p[SineNode::kFrequency] >= 0.5 * ctx.sample_rate) {
        diags.error("E_NYQUIST", "frequency_hz must be below the Nyquist frequency",
                    ctx.field_path + ".parameters.frequency_hz", ctx.node_id);
    }
}

// ---- sf.source.noise --------------------------------------------------------
// The level per Hz is the same at every sample rate: what is heard below 20 kHz
// (and whatever is filtered out of it downstream) must not depend on how far
// the spectrum extends above it. White noise is therefore scaled by
// sqrt(fs / 48k) - at 96 kHz its total rms is 3 dB higher, all of it
// ultrasonic. Pink: a fixed digital filter stretches with fs, which leaves a 1/f
// density unchanged. Brown: the leak keeps its corner in Hz.

class NoiseNode final : public SegmentedNode {
public:
    enum Param : uint32_t { kColor, kGain, kParamCount };
    explicit NoiseNode(uint64_t seed) : SegmentedNode(kParamCount), seed_(seed) {}

protected:
    bool on_prepare() override {
        gain_.configure(sample_rate(), 10.0);
        return true;
    }
    void on_reset() noexcept override {
        rng_.reseed(seed_);
        b0_ = b1_ = b2_ = b3_ = b4_ = b5_ = b6_ = 0.0;
        brown_ = 0.0;
        gain_.reset(param(kGain));
    }
    void on_parameter(uint32_t index, double value) noexcept override {
        if (index == kGain) gain_.set_target(value);
    }
    void render(const NodeIO& io, uint32_t offset, uint32_t count) noexcept override {
        float* out = output_channel(io, 0, 0);
        if (out == nullptr) return;
        const int color = static_cast<int>(param(kColor));
        const double ng = white_noise_gain(sample_rate());
        const double leak = std::pow(1.0 / 1.02, 48000.0 / sample_rate());
        const double brown_in = (1.0 - leak) * ng;
        for (uint32_t i = 0; i < count; ++i) {
            const double white = static_cast<double>(rng_.next_bipolar());
            double v = ng * white;
            if (color == 1) {
                // Paul Kellet's refined pink noise filter (~ -3 dB/oct).
                b0_ = 0.99886 * b0_ + white * 0.0555179;
                b1_ = 0.99332 * b1_ + white * 0.0750759;
                b2_ = 0.96900 * b2_ + white * 0.1538520;
                b3_ = 0.86650 * b3_ + white * 0.3104856;
                b4_ = 0.55000 * b4_ + white * 0.5329522;
                b5_ = -0.7616 * b5_ - white * 0.0168980;
                v = (b0_ + b1_ + b2_ + b3_ + b4_ + b5_ + b6_ + white * 0.5362) * 0.11;
                b6_ = white * 0.115926;
            } else if (color == 2) {
                // Leaky integrator (~ -6 dB/oct).
                brown_ = leak * brown_ + brown_in * white;
                v = brown_ * 3.5;
            }
            out[offset + i] = static_cast<float>(gain_.next() * v);
        }
    }

private:
    uint64_t seed_;
    Random rng_;
    double b0_ = 0, b1_ = 0, b2_ = 0, b3_ = 0, b4_ = 0, b5_ = 0, b6_ = 0;
    double brown_ = 0.0;
    LinearSmoother gain_;
};

}  // namespace

NodeDescriptor make_sine_descriptor() {
    NodeDescriptor d;
    d.type = "sf.source.sine";
    d.node_version = 1;
    d.label = "Sine";
    d.category = "source";
    d.description = "Continuous sine oscillator (pipeline / test node).";
    d.ports = {audio_out("audio_out", 1)};
    d.parameters = {
        float_param("frequency_hz", "Frequency", "Hz", 440.0, 1.0, 20000.0, "log", 5.0, UpdateRate::Sample),
        float_param("gain", "Gain", "normalized", 0.25, 0.0, 1.0, "linear", 10.0, UpdateRate::Sample),
    };
    d.factory = [](const NodeCreateContext&) { return std::make_unique<SineNode>(); };
    d.validate = validate_sine;
    return d;
}

NodeDescriptor make_noise_descriptor() {
    NodeDescriptor d;
    d.type = "sf.source.noise";
    d.node_version = 1;
    d.label = "Noise";
    d.category = "source";
    d.description = "Seeded continuous noise (white / pink / brown). Gate it with sf.envelope.ad.";
    d.ports = {audio_out("audio_out", 1)};
    d.parameters = {
        enum_param("color", "Colour", {"white", "pink", "brown"}, 0, false),
        float_param("gain", "Gain", "normalized", 0.5, 0.0, 1.0, "linear", 10.0, UpdateRate::Sample),
    };
    d.factory = [](const NodeCreateContext& ctx) { return std::make_unique<NoiseNode>(ctx.node_seed); };
    return d;
}

}  // namespace sonoforge::dsp
