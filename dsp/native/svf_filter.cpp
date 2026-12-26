// sf.filter.svf — topology-preserving state variable filter (Simper / Zavalishin).

#include <cmath>

#include "native_nodes.hpp"
#include "node_base.hpp"

namespace sonoforge::dsp {
namespace {

enum Param : uint32_t { kMode, kCutoff, kResonance, kParamCount };

class SvfFilter final : public SegmentedNode {
public:
    SvfFilter() : SegmentedNode(kParamCount) {}

protected:
    bool on_prepare() override {
        cutoff_.configure(sample_rate(), 10.0);
        return true;
    }
    void on_reset() noexcept override {
        ic1_ = ic2_ = 0.0;
        cutoff_.reset(param(kCutoff));
        update(cutoff_.current());
    }
    void on_parameter(uint32_t index, double value) noexcept override {
        if (index == kCutoff) cutoff_.set_target(value);
        else update(cutoff_.current());
    }
    void render(const NodeIO& io, uint32_t offset, uint32_t count) noexcept override {
        const float* in = input_channel(io, 0, 0);
        float* out = output_channel(io, 0, 0);
        if (out == nullptr) return;
        const int mode = static_cast<int>(param(kMode));
        for (uint32_t i = 0; i < count; ++i) {
            if (cutoff_.smoothing()) update(cutoff_.next());
            const double v0 = in != nullptr ? static_cast<double>(in[offset + i]) : 0.0;
            const double v3 = v0 - ic2_;
            const double v1 = a1_ * ic1_ + a2_ * v3;
            const double v2 = ic2_ + a2_ * ic1_ + a3_ * v3;
            ic1_ = 2.0 * v1 - ic1_;
            ic2_ = 2.0 * v2 - ic2_;
            double y;
            switch (mode) {
                case 1: y = v0 - k_ * v1 - v2; break;      // highpass
                case 2: y = v1; break;                     // bandpass
                case 3: y = v0 - k_ * v1; break;           // notch (low + high)
                default: y = v2; break;                    // lowpass
            }
            out[offset + i] = static_cast<float>(y);
        }
        if (std::fabs(ic1_) < 1e-25) ic1_ = 0.0;
        if (std::fabs(ic2_) < 1e-25) ic2_ = 0.0;
    }

private:
    void update(double cutoff) noexcept {
        const double fc = std::clamp(cutoff, 10.0, 0.49 * sample_rate());
        const double g = std::tan(kPi * fc / sample_rate());
        k_ = 1.0 / param(kResonance);
        a1_ = 1.0 / (1.0 + g * (g + k_));
        a2_ = g * a1_;
        a3_ = g * a2_;
    }

    double ic1_ = 0.0, ic2_ = 0.0;
    double k_ = 1.414, a1_ = 0.0, a2_ = 0.0, a3_ = 0.0;
    LinearSmoother cutoff_;
};

void validate_svf(const NodeDescriptor&, const ResolvedParameterValues& p, const NodeValidationContext& ctx,
                  Diagnostics& diags) {
    if (p[kCutoff] >= 0.49 * ctx.sample_rate) {
        diags.warning("W_CUTOFF_CLAMPED", "cutoff_hz above 0.49 * sample_rate is clamped at runtime",
                      ctx.field_path + ".parameters.cutoff_hz", ctx.node_id);
    }
}

}  // namespace

NodeDescriptor make_svf_descriptor() {
    NodeDescriptor d;
    d.type = "sf.filter.svf";
    d.node_version = 1;
    d.label = "State Variable Filter";
    d.category = "filter";
    d.description = "12 dB/oct lowpass / highpass / bandpass / notch.";
    d.ports = {audio_in("audio_in", 1), audio_out("audio_out", 1)};
    d.parameters = {
        enum_param("mode", "Mode", {"lowpass", "highpass", "bandpass", "notch"}, 0, false),
        float_param("cutoff_hz", "Cutoff", "Hz", 2000.0, 20.0, 20000.0, "log", 10.0, UpdateRate::Sample),
        float_param("resonance", "Q", "ratio", 0.707, 0.5, 20.0, "log", 0.0, UpdateRate::Block),
    };
    d.factory = [](const NodeCreateContext&) { return std::make_unique<SvfFilter>(); };
    d.validate = validate_svf;
    return d;
}

}  // namespace sonoforge::dsp
