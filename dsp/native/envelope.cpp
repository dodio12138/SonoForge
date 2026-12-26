// sf.envelope.ad — triggered attack/decay VCA.
// out = in * env * level. Re-triggers start the attack from the current level
// (no click).

#include <cmath>

#include "native_nodes.hpp"
#include "node_base.hpp"

namespace sonoforge::dsp {
namespace {

enum Param : uint32_t { kAttackMs, kDecayMs, kCurve, kLevel, kParamCount };

class EnvelopeAD final : public SegmentedNode {
public:
    EnvelopeAD() : SegmentedNode(kParamCount) {}

protected:
    bool on_prepare() override {
        level_.configure(sample_rate(), 10.0);
        return true;
    }
    void on_reset() noexcept override {
        stage_ = Stage::Idle;
        env_ = 0.0;
        level_.reset(param(kLevel));
    }
    void on_parameter(uint32_t index, double value) noexcept override {
        if (index == kLevel) level_.set_target(value);
    }
    void on_trigger(uint32_t, uint64_t) noexcept override {
        const double sr = sample_rate();
        const double attack_samples = param(kAttackMs) * sr / 1000.0;
        const double decay_samples = std::max(1.0, param(kDecayMs) * sr / 1000.0);
        exponential_ = static_cast<int>(param(kCurve)) == 1;
        decay_coef_ = std::exp(-6.907755278982137 / decay_samples);  // -60 dB over decay
        decay_step_ = 1.0 / decay_samples;
        if (attack_samples < 1.0) {
            env_ = 1.0;
            stage_ = Stage::Decay;
        } else {
            attack_step_ = (1.0 - env_) / attack_samples;
            stage_ = Stage::Attack;
        }
    }
    void render(const NodeIO& io, uint32_t offset, uint32_t count) noexcept override {
        const float* in = input_channel(io, 0, 0);
        float* out = output_channel(io, 0, 0);
        if (out == nullptr) return;
        for (uint32_t i = 0; i < count; ++i) {
            switch (stage_) {
                case Stage::Attack:
                    env_ += attack_step_;
                    if (env_ >= 1.0) {
                        env_ = 1.0;
                        stage_ = Stage::Decay;
                    }
                    break;
                case Stage::Decay:
                    if (exponential_) {
                        env_ *= decay_coef_;
                        if (env_ < 1e-5) {
                            env_ = 0.0;
                            stage_ = Stage::Idle;
                        }
                    } else {
                        env_ -= decay_step_;
                        if (env_ <= 0.0) {
                            env_ = 0.0;
                            stage_ = Stage::Idle;
                        }
                    }
                    break;
                case Stage::Idle: break;
            }
            const double x = in != nullptr ? static_cast<double>(in[offset + i]) : 0.0;
            out[offset + i] = static_cast<float>(x * env_ * level_.next());
        }
    }

private:
    enum class Stage { Idle, Attack, Decay };
    Stage stage_ = Stage::Idle;
    double env_ = 0.0;
    double attack_step_ = 0.0;
    double decay_coef_ = 0.0;
    double decay_step_ = 0.0;
    bool exponential_ = true;
    LinearSmoother level_;
};

}  // namespace

NodeDescriptor make_envelope_ad_descriptor() {
    NodeDescriptor d;
    d.type = "sf.envelope.ad";
    d.node_version = 1;
    d.label = "AD Envelope";
    d.category = "envelope";
    d.description = "Triggered attack/decay envelope applied to the input signal.";
    d.ports = {audio_in("audio_in", 1), event_in("trigger"), audio_out("audio_out", 1)};
    d.parameters = {
        float_param("attack_ms", "Attack", "ms", 1.0, 0.0, 5000.0, "log", 0.0, UpdateRate::Block),
        float_param("decay_ms", "Decay", "ms", 200.0, 1.0, 30000.0, "log", 0.0, UpdateRate::Block,
                    "Linear: time to zero. Exponential: time to -60 dB."),
        enum_param("curve", "Curve", {"linear", "exponential"}, 1, false),
        float_param("level", "Level", "normalized", 1.0, 0.0, 1.0, "linear", 10.0, UpdateRate::Sample),
    };
    d.factory = [](const NodeCreateContext&) { return std::make_unique<EnvelopeAD>(); };
    return d;
}

}  // namespace sonoforge::dsp
