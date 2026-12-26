// sf.effect.room — small-room reverb: early reflections + diffuse late field
// (late_reverb.hpp). decay_s is the T60 at low and mid frequencies. High
// frequencies lose more at every reflection:
//
//   1 / T60(10 kHz) = 1 / decay_s + a / (60 tau)
//
// with a = 6.5 log10(1 + (10 kHz / fc)^2) dB per reflection, fc = 12 kHz
// (damping 0) .. 1.5 kHz (damping 1), and tau = 37.9 ms * scale the time between
// reflections: the same surfaces damp a small room faster than a large one.
// audio_out is mono; stereo_out is its stereo version: connect one or the other.
//
// Real recordings are never anechoic; even a short, quiet room makes a dry
// modal synthesis sound far less "synthetic". All buffers are allocated in
// prepare(); process() is real-time safe and block-size independent.

#include <array>
#include <cmath>
#include <vector>

#include "late_reverb.hpp"
#include "native_nodes.hpp"
#include "node_base.hpp"

namespace sonoforge::dsp {
namespace {

enum Param : uint32_t { kSize, kDecay, kDamping, kEarly, kMix, kPredelay, kParamCount };

constexpr double kReflectionMs = 37.9;   // mean time between reflections at scale 1
constexpr double kLateGain = 0.19;       // keeps the late energy of the earlier 4-line version
constexpr std::array<double, 6> kTapMs = {7.3, 11.9, 17.1, 23.3, 29.9, 37.7};      // early reflections
constexpr std::array<double, 6> kTapGain = {0.80, -0.65, 0.55, -0.45, 0.36, -0.30};
constexpr std::array<double, 6> kTapPan = {-0.6, 0.7, 0.2, -0.8, 0.5, -0.3};       // -1 left .. 1 right (stereo_out)
constexpr double kMaxScale = 1.6;
constexpr double kMaxPredelayMs = 60.0;

class Room final : public SegmentedNode {
public:
    Room() : SegmentedNode(kParamCount) {}

protected:
    bool on_prepare() override {
        const double sr = sample_rate();
        const auto samples = [&](double ms) { return static_cast<size_t>(std::ceil(ms * sr / 1000.0)) + 4; };
        late_.prepare(sr, kMaxScale);
        for (size_t t = 0; t < kTapPan.size(); ++t) {  // constant power, 1 in both channels at the centre
            const double angle = (kTapPan[t] + 1.0) * kPi / 4.0;
            pan_left_[t] = std::sqrt(2.0) * std::cos(angle);
            pan_right_[t] = std::sqrt(2.0) * std::sin(angle);
        }
        input_.assign(samples(kMaxPredelayMs + kTapMs.back() * kMaxScale), 0.0);
        mix_.configure(sr, 20.0);
        return true;
    }

    void on_reset() noexcept override {
        late_.reset();
        std::fill(input_.begin(), input_.end(), 0.0);
        input_pos_ = 0;
        mix_.reset(param(kMix));
        update();
    }

    void on_parameter(uint32_t index, double value) noexcept override {
        if (index == kMix) mix_.set_target(value);
        else update();
    }

    void render(const NodeIO& io, uint32_t offset, uint32_t count) noexcept override {
        const float* in = input_channel(io, 0, 0);
        float* out = output_channel(io, 0, 0);
        float* left = output_channel(io, 1, 0);
        float* right = output_channel(io, 1, 1);
        const size_t in_len = input_.size();
        for (uint32_t i = 0; i < count; ++i) {
            const double x = in != nullptr ? static_cast<double>(in[offset + i]) : 0.0;
            input_[input_pos_] = x;
            auto tap = [&](size_t delay) { return input_[(input_pos_ + in_len - delay) % in_len]; };

            double early = 0.0, early_left = 0.0, early_right = 0.0;
            for (size_t t = 0; t < kTapMs.size(); ++t) {
                const double e = kTapGain[t] * tap(tap_delay_[t]);
                early += e;
                early_left += pan_left_[t] * e;
                early_right += pan_right_[t] * e;
            }
            double late_a = 0.0, late_b = 0.0;
            late_.process(tap(predelay_), late_a, late_b);
            input_pos_ = (input_pos_ + 1) % in_len;

            const double m = mix_.next();
            const double dry = (1.0 - m) * x;
            const auto mixed = [&](double e, double l) {
                return static_cast<float>(dry + m * (early_level_ * e + kLateGain * l));
            };
            if (out != nullptr) out[offset + i] = mixed(early, late_a);
            if (left != nullptr) left[offset + i] = mixed(early_left, late_a);
            if (right != nullptr) right[offset + i] = mixed(early_right, late_b);
        }
    }

private:
    void update() noexcept {
        const double sr = sample_rate();
        const double scale = 0.35 + (kMaxScale - 0.35) * param(kSize);
        predelay_ = std::min(input_.size() - 1, static_cast<size_t>(std::lround(param(kPredelay) * sr / 1000.0)));
        for (size_t t = 0; t < kTapMs.size(); ++t) {
            tap_delay_[t] = std::min(input_.size() - 1,
                                     predelay_ + static_cast<size_t>(std::lround(kTapMs[t] * scale * sr / 1000.0)));
        }
        const double damping = param(kDamping), t60 = param(kDecay);
        const double fc = 12000.0 * std::pow(1500.0 / 12000.0, damping);
        const double loss_db = 6.5 * std::log10(1.0 + (10000.0 / fc) * (10000.0 / fc));
        const double t60_high = 1.0 / (1.0 / t60 + loss_db / (60.0 * kReflectionMs * scale / 1000.0));
        late_.configure(scale, LateDecay{t60, t60, t60_high, 5500.0 * std::pow(2800.0 / 5500.0, damping)});
        early_level_ = 0.6 * param(kEarly);
    }

    LateReverb late_;
    std::array<double, 6> pan_left_{}, pan_right_{};
    std::vector<double> input_;
    size_t input_pos_ = 0;
    size_t predelay_ = 0;
    std::array<size_t, 6> tap_delay_{};
    double early_level_ = 0.0;
    LinearSmoother mix_;
};

}  // namespace

NodeDescriptor make_room_descriptor() {
    NodeDescriptor d;
    d.type = "sf.effect.room";
    d.node_version = 1;
    d.label = "Room";
    d.category = "effect";
    d.description = "Small-room reverb: early reflections plus a diffuse late field.";
    d.ports = {audio_in("audio_in", 1), audio_out("audio_out", 1),
               audio_out("stereo_out", 2, "Stereo version of audio_out: panned early reflections, uncorrelated late field.")};
    d.parameters = {
        float_param("size", "Room volume", "normalized", 0.4, 0.0, 1.0, "linear", 0.0, UpdateRate::Block),
        float_param("decay_s", "Reverb time (T60)", "s", 0.6, 0.1, 6.0, "log", 0.0, UpdateRate::Block),
        float_param("damping", "High absorption", "normalized", 0.5, 0.0, 1.0, "linear", 0.0, UpdateRate::Block,
                    "0 = bright reflective room, 1 = soft furnishings."),
        float_param("early", "Early reflections", "normalized", 0.6, 0.0, 1.0, "linear", 0.0, UpdateRate::Block),
        float_param("mix", "Wet mix", "normalized", 0.2, 0.0, 1.0, "linear", 20.0, UpdateRate::Sample),
        float_param("predelay_ms", "Pre-delay", "ms", 4.0, 0.0, 60.0, "linear", 0.0, UpdateRate::Block),
    };
    d.factory = [](const NodeCreateContext&) { return std::make_unique<Room>(); };
    return d;
}

}  // namespace sonoforge::dsp
