// sf.utility.stereo_width — mono -> stereo with a controllable, measurable width.
//
//   mid  = x
//   side = width * D(x)        D = chain of Schroeder allpasses (unit power, noise-like phase)
//   L = mid + side,  R = mid - side,  then balance
//
// Because D preserves power, `width` is exactly the side/mid rms ratio that
// python/optimization measures on stereo recordings (correlation =
// (1 - w^2) / (1 + w^2)). `high_boost` makes high frequencies wider than low
// ones, as with spaced microphones. Buffers are allocated in prepare().

#include <array>
#include <cmath>
#include <vector>

#include "native_nodes.hpp"
#include "node_base.hpp"

namespace sonoforge::dsp {
namespace {

enum Param : uint32_t { kWidth, kHighBoost, kBalance, kSideLow, kSideLowMid, kSideHighMid, kSideHigh, kParamCount };

constexpr std::array<double, 4> kAllpassMs = {2.31, 3.67, 5.21, 7.13};
constexpr double kAllpassGain = 0.6;

class StereoWidth final : public SegmentedNode {
public:
    StereoWidth() : SegmentedNode(kParamCount) {}

protected:
    bool on_prepare() override {
        for (size_t i = 0; i < kAllpassMs.size(); ++i) {
            delays_[i].assign(static_cast<size_t>(std::lround(kAllpassMs[i] * sample_rate() / 1000.0)) + 1, 0.0);
        }
        width_.configure(sample_rate(), 20.0);
        balance_.configure(sample_rate(), 20.0);
        // Side high-shelf split at ~1.5 kHz (one-pole).
        split_ = 1.0 - std::exp(-kTwoPi * 1500.0 / sample_rate());
        // Per-band side gains: crossovers at 500 Hz, 2 kHz, 8 kHz (the bands
        // in which python/optimization measures stereo width).
        for (size_t k = 0; k < 3; ++k) xo_[k] = 1.0 - std::exp(-kTwoPi * kXoverHz[k] / sample_rate());
        return true;
    }
    void on_reset() noexcept override {
        for (auto& d : delays_) std::fill(d.begin(), d.end(), 0.0);
        pos_.fill(0);
        lp_ = 0.0;
        xs_.fill(0.0);
        width_.reset(param(kWidth));
        balance_.reset(param(kBalance));
    }
    void on_parameter(uint32_t index, double value) noexcept override {
        if (index == kWidth) width_.set_target(value);
        else if (index == kBalance) balance_.set_target(value);
    }
    void render(const NodeIO& io, uint32_t offset, uint32_t count) noexcept override {
        const float* in = input_channel(io, 0, 0);
        float* left = output_channel(io, 0, 0);
        float* right = output_channel(io, 0, 1);
        if (left == nullptr || right == nullptr) return;
        const double boost = param(kHighBoost);
        std::array<double, 4> g{};
        bool banded = false;
        for (size_t k = 0; k < 4; ++k) {
            const double db = param(kSideLow + static_cast<uint32_t>(k));
            g[k] = std::pow(10.0, db / 20.0);
            banded = banded || std::fabs(db) > 1e-6;
        }
        for (uint32_t i = 0; i < count; ++i) {
            const double x = in != nullptr ? static_cast<double>(in[offset + i]) : 0.0;
            double d = x;
            for (size_t k = 0; k < delays_.size(); ++k) {  // Schroeder allpass: y = -g d + z, z' = d + g y
                auto& buf = delays_[k];
                const double z = buf[pos_[k]];
                const double y = -kAllpassGain * d + z;
                buf[pos_[k]] = d + kAllpassGain * y;
                pos_[k] = (pos_[k] + 1) % buf.size();
                d = y;
            }
            // Frequency-dependent width: highs scaled by (1 + boost), lows by (1 - boost/2).
            lp_ += split_ * (d - lp_);
            double side = width_.next() * ((1.0 - 0.5 * boost) * lp_ + (1.0 + boost) * (d - lp_));
            if (banded) {   // split the side signal into 4 bands and scale each
                for (size_t k = 0; k < 3; ++k) xs_[k] += xo_[k] * (side - xs_[k]);
                side = g[0] * xs_[0] + g[1] * (xs_[1] - xs_[0]) + g[2] * (xs_[2] - xs_[1]) + g[3] * (side - xs_[2]);
            }
            const double bal = balance_.next();
            left[offset + i] = static_cast<float>((x + side) * std::min(1.0, 1.0 - bal));
            right[offset + i] = static_cast<float>((x - side) * std::min(1.0, 1.0 + bal));
        }
    }

private:
    std::array<std::vector<double>, 4> delays_;
    std::array<size_t, 4> pos_{};
    static constexpr std::array<double, 3> kXoverHz = {500.0, 2000.0, 8000.0};
    std::array<double, 3> xo_{}, xs_{};
    double lp_ = 0.0, split_ = 0.0;
    LinearSmoother width_, balance_;
};

}  // namespace

NodeDescriptor make_stereo_width_descriptor() {
    NodeDescriptor d;
    d.type = "sf.utility.stereo_width";
    d.node_version = 1;
    d.label = "Stereo Width";
    d.category = "utility";
    d.description = "Mono to stereo with decorrelated side signal; width = side/mid rms ratio.";
    d.ports = {audio_in("audio_in", 1), audio_out("audio_out", 2)};
    d.parameters = {
        float_param("width", "Width", "ratio", 0.3, 0.0, 2.0, "linear", 20.0, UpdateRate::Sample,
                    "Side/mid ratio: 0 = mono, 1 = fully decorrelated."),
        float_param("high_boost", "Wider highs", "normalized", 0.3, 0.0, 1.0, "linear", 0.0, UpdateRate::Block,
                    "Make high frequencies wider than lows (spaced microphones)."),
        float_param("balance", "Balance", "normalized", 0.0, -1.0, 1.0, "linear", 20.0, UpdateRate::Sample,
                    "-1 = left only, 1 = right only."),
        float_param("side_low_db", "Width <500 Hz", "dB", 0.0, -24.0, 24.0, "linear", 0.0, UpdateRate::Block,
                    "Extra side gain per band (0 = as set by width / high_boost)."),
        float_param("side_lowmid_db", "Width 0.5–2 kHz", "dB", 0.0, -24.0, 24.0, "linear", 0.0, UpdateRate::Block),
        float_param("side_highmid_db", "Width 2–8 kHz", "dB", 0.0, -24.0, 24.0, "linear", 0.0, UpdateRate::Block),
        float_param("side_high_db", "Width >8 kHz", "dB", 0.0, -24.0, 24.0, "linear", 0.0, UpdateRate::Block),
    };
    d.factory = [](const NodeCreateContext&) { return std::make_unique<StereoWidth>(); };
    return d;
}

}  // namespace sonoforge::dsp
