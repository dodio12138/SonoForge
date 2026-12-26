// sf.effect.space — propagation from the object to the microphone
// (docs/research report, P6): direct path with 1/r spreading and air
// absorption, the coherent image source of the floor / table the object
// rests on (a comb filter for close sources), first-order early reflections
// of a shoebox room, and a late reverb whose T60 is set per band (low / mid /
// high: natural rooms decay fastest at high frequencies; late_reverb.hpp), so
// the direct-to-reverberant ratio follows the distance as in a real room.
//
// audio_out is mono. stereo_out carries the same direct sound and floor image
// in both channels, with the early reflections arriving from different sides
// and an uncorrelated late field: connect one or the other.
//
// All buffers are allocated in prepare(); process() is real-time safe and
// block-size independent.

#include <algorithm>
#include <array>
#include <cmath>
#include <vector>

#include "late_reverb.hpp"
#include "native_nodes.hpp"
#include "node_base.hpp"

namespace sonoforge::dsp {
namespace {

enum Param : uint32_t { kDistance, kSourceH, kMicH, kFloorReflect, kFloorLpHz, kRoomSize, kWallReflect, kT60Low,
                        kT60Mid, kT60High, kReverbDb, kEarlyDb, kParamCount };

constexpr double kC = 343.0;
constexpr int kTaps = 6;
constexpr double kMaxDelayS = 0.25;
constexpr double kMaxLateScale = 2.5;
// Where each early reflection comes from, -1 = left .. 1 = right (stereo_out).
constexpr std::array<double, kTaps> kTapPan = {-0.8, 0.8, 0.15, -0.45, 0.55, -0.2};

// Output gain of the late field; keeps the reverberant energy per reverb_db of
// the earlier 8-line version.
constexpr double kLateGain = 0.0854;

// One-pole low-pass.
struct OnePole {
    double a = 0, y = 0;
    void set(double fc, double sr) noexcept { a = 1.0 - std::exp(-kTwoPi * std::min(fc, 0.45 * sr) / sr); }
    double run(double x) noexcept { return y += a * (x - y); }
};

class Space final : public SegmentedNode {
public:
    Space() : SegmentedNode(kParamCount) {}

protected:
    bool on_prepare() override {
        const double sr = sample_rate();
        input_.assign(static_cast<size_t>(kMaxDelayS * sr) + 8, 0.0);
        late_.prepare(sr, kMaxLateScale);
        for (size_t t = 0; t < kTaps; ++t) {  // constant power, 1 in both channels at the centre
            const double angle = (kTapPan[t] + 1.0) * kPi / 4.0;
            pan_left_[t] = std::sqrt(2.0) * std::cos(angle);
            pan_right_[t] = std::sqrt(2.0) * std::sin(angle);
        }
        return true;
    }
    void on_reset() noexcept override {
        std::fill(input_.begin(), input_.end(), 0.0);
        late_.reset();
        pos_ = 0;
        air_.y = floor_lp_.y = 0;
        update();
    }
    void on_parameter(uint32_t, double) noexcept override { update(); }

    void render(const NodeIO& io, uint32_t offset, uint32_t count) noexcept override {
        const float* in = input_channel(io, 0, 0);
        float* out = output_channel(io, 0, 0);
        float* left = output_channel(io, 1, 0);
        float* right = output_channel(io, 1, 1);
        const size_t n = input_.size();
        for (uint32_t i = 0; i < count; ++i) {
            const double x = in != nullptr ? static_cast<double>(in[offset + i]) : 0.0;
            input_[pos_] = x;
            auto tap = [&](double delay) {   // fractional delay, linear interpolation
                const double d = std::clamp(delay, 0.0, static_cast<double>(n - 3));
                const auto k = static_cast<size_t>(d);
                const double f = d - static_cast<double>(k);
                const double a = input_[(pos_ + n - k) % n], b = input_[(pos_ + n - k - 1) % n];
                return a + f * (b - a);
            };
            double y = direct_gain_ * air_.run(tap(direct_delay_));
            y += floor_gain_ * floor_lp_.run(tap(floor_delay_));
            double early = 0.0, early_left = 0.0, early_right = 0.0;
            for (size_t t = 0; t < kTaps; ++t) {
                const double e = tap_gain_[t] * tap(tap_delay_[t]);
                early += e;
                early_left += pan_left_[t] * e;
                early_right += pan_right_[t] * e;
            }
            double late_a = 0.0, late_b = 0.0;
            late_.process(tap(predelay_), late_a, late_b);
            if (out != nullptr) out[offset + i] = static_cast<float>(y + early + late_out_ * late_a);
            if (left != nullptr) left[offset + i] = static_cast<float>(y + early_left + late_out_ * late_a);
            if (right != nullptr) right[offset + i] = static_cast<float>(y + early_right + late_out_ * late_b);
            pos_ = (pos_ + 1) % n;
        }
    }

private:
    void update() noexcept {
        const double sr = sample_rate();
        const double r = param(kDistance);
        const double hs = param(kSourceH), hm = param(kMicH);
        const double dz = hm - hs;
        const double dh = std::sqrt(std::max(0.0, r * r - dz * dz));
        const double direct = std::max(0.02, r);
        const double image = std::sqrt(dh * dh + (hm + hs) * (hm + hs));
        // Gains are relative to 1 m: a source at 1 m with no reflections is unity.
        direct_gain_ = 1.0 / direct;
        direct_delay_ = 0.0;   // the direct sound is the time reference
        floor_gain_ = param(kFloorReflect) / std::max(0.02, image);
        floor_delay_ = std::max(0.0, (image - direct) / kC * sr);
        floor_lp_.set(param(kFloorLpHz), sr);
        // Air absorption ~ 0.005 dB/m at 1 kHz rising ~f^1.45 (0.1 dB/m at 8 kHz):
        // a one-pole low-pass whose -3 dB point gives that loss at 8 kHz.
        const double loss8k = 0.1 * r;   // dB at 8 kHz
        const double g = std::pow(10.0, -loss8k / 20.0);
        const double fc = loss8k < 1e-4 ? 0.45 * sr : 8000.0 * g / std::sqrt(std::max(1e-9, 1.0 - g * g));
        air_.set(std::min(fc, 0.45 * sr), sr);
        // Early reflections: walls, ceiling of a shoebox L x 0.8L x 0.6L
        // around the source; first-order images.
        const double L = param(kRoomSize);
        const std::array<double, kTaps> extra = {0.5 * L, 0.6 * L, 0.4 * L, 0.7 * L, 0.6 * L + hs, 0.9 * L};
        const double wall = param(kWallReflect) * std::pow(10.0, param(kEarlyDb) / 20.0);
        double last = 0.0;
        for (int t = 0; t < kTaps; ++t) {
            const double path = direct + 2.0 * extra[static_cast<size_t>(t)] * (0.85 + 0.05 * t);
            tap_delay_[static_cast<size_t>(t)] = std::min((path - direct) / kC * sr, kMaxDelayS * sr * 0.9);
            tap_gain_[static_cast<size_t>(t)] = (t % 2 == 0 ? 1.0 : -1.0) * wall / path;
            last = std::max(last, tap_delay_[static_cast<size_t>(t)]);
        }
        predelay_ = last;
        // Late field: level independent of distance (diffuse), so the
        // direct-to-reverberant ratio falls with distance.
        late_out_ = std::pow(10.0, param(kReverbDb) / 20.0) * kLateGain;
        late_.configure(std::clamp(L / 4.0, 0.4, kMaxLateScale),
                        LateDecay{param(kT60Low), param(kT60Mid), param(kT60High), 3500.0});
    }

    std::vector<double> input_;
    LateReverb late_;
    std::array<double, kTaps> tap_delay_{}, tap_gain_{}, pan_left_{}, pan_right_{};
    OnePole air_, floor_lp_;
    size_t pos_ = 0;
    double direct_gain_ = 1, direct_delay_ = 0, floor_gain_ = 0, floor_delay_ = 0, predelay_ = 0, late_out_ = 0;
};

}  // namespace

NodeDescriptor make_space_descriptor() {
    NodeDescriptor d;
    d.type = "sf.effect.space";
    d.node_version = 1;
    d.label = "Space";
    d.category = "effect";
    d.description = "Propagation to the microphone: 1/r and air absorption, floor/table image source, early "
                    "reflections and a 3-band-T60 late reverb (direct-to-reverberant ratio follows distance).";
    d.ports = {audio_in("audio_in", 1), audio_out("audio_out", 1),
               audio_out("stereo_out", 2, "Stereo version of audio_out: panned early reflections, uncorrelated late field.")};
    auto f = [](const char* id, const char* label, const char* unit, double def, double lo, double hi,
                const char* map = "linear", const char* desc = "") {
        return float_param(id, label, unit, def, lo, hi, map, 0.0, UpdateRate::Block, desc);
    };
    d.parameters = {
        f("distance_m", "Distance", "m", 0.5, 0.05, 30.0, "log", "Source-microphone distance (gain is 1 at 1 m)."),
        f("source_height_m", "Source height", "m", 0.05, 0.0, 3.0, "linear", "Height of the sounding object above the floor/table."),
        f("mic_height_m", "Microphone height", "m", 0.3, 0.0, 3.0),
        f("floor_reflect", "Ground reflection", "ratio", 0.7, 0.0, 1.0, "linear", "0 = absorbing floor, 1 = hard table."),
        f("floor_lp_hz", "Ground reflection cutoff", "Hz", 8000.0, 300.0, 20000.0, "log"),
        f("room_size_m", "Room size", "m", 4.0, 1.0, 30.0, "log"),
        f("wall_reflect", "Wall reflection", "ratio", 0.6, 0.0, 1.0),
        f("t60_low", "Low T60", "s", 0.45, 0.05, 10.0, "log", "Below ~300 Hz."),
        f("t60_mid", "Mid T60", "s", 0.4, 0.05, 10.0, "log"),
        f("t60_high", "High T60", "s", 0.25, 0.05, 10.0, "log", "Above ~3.5 kHz."),
        f("reverb_db", "Reverb level", "dB", -18.0, -80.0, 12.0),
        f("early_db", "Early reflection level", "dB", 0.0, -60.0, 12.0),
    };
    d.factory = [](const NodeCreateContext&) { return std::make_unique<Space>(); };
    return d;
}

}  // namespace sonoforge::dsp
