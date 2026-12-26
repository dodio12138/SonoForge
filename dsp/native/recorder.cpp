// What a microphone and recorder add to every real recording - absent from a
// pure synthesis, and one of the clearest "this is synthetic" cues in the
// spectral comparison with ESC-50 (synthesis carried 15-50 dB more energy
// above 16 kHz, no room tone, and perfectly clean silences).
//
// sf.effect.recorder — mono:
//   low cut    2nd-order high-pass (handling noise / wind filters, small
//              capsules), `lowcut_hz`
//   high cut   2nd-order low-pass (capsule roll-off, air at distance, the
//              anti-alias / codec band limit), `highcut_hz`
//   drive      soft saturation (tanh) of loud transients: preamps and
//              converters compress gunshots and slams, `drive_db`
//   self noise room tone + preamp hiss, white / pink / brown, `noise_db`
//   band limit steep (8th-order Butterworth, 48 dB/oct) cut of the codec /
//              sample rate the recording passed through: most field and web
//              recordings stop at 11-20 kHz (MP3 / AAC low-pass, 22.05 or
//              32 kHz originals), `bandlimit_hz` (>= 0.45 fs = off)
//
// sf.utility.drift — mono: slow random intensity variation. Real sources are
//   never perfectly steady (fire flares up, wind and engines surge, a hand
//   rubs harder and softer); the comparison showed 10-20 dB too little
//   envelope modulation at 0.5-3 Hz. The level is Gaussian in dB with a
//   standard deviation of exactly depth_db (three smoothed random processes at
//   rate, 2.7 rate and 7.3 rate) plus flutter_db (independent, at flutter_hz);
//   the average power is left unchanged.

#include <array>
#include <cmath>

#include "native_nodes.hpp"
#include "node_base.hpp"
#include "slow_noise.hpp"
#include "sonoforge/random.hpp"

namespace sonoforge::dsp {
namespace {

// RBJ biquad (direct form II transposed).
struct Biquad {
    double b0 = 1, b1 = 0, b2 = 0, a1 = 0, a2 = 0, z1 = 0, z2 = 0;
    void lowpass(double fc, double sr) noexcept { design(fc, sr, false); }
    void highpass(double fc, double sr) noexcept { design(fc, sr, true); }
    void design(double fc, double sr, bool high, double q = 0.70710678) noexcept {
        const double w = kTwoPi * std::min(fc, 0.47 * sr) / sr;
        const double alpha = std::sin(w) / (2.0 * q);
        const double c = std::cos(w);
        const double a0 = 1.0 + alpha;
        if (high) {
            b0 = (1.0 + c) / 2.0 / a0;
            b1 = -(1.0 + c) / a0;
        } else {
            b0 = (1.0 - c) / 2.0 / a0;
            b1 = (1.0 - c) / a0;
        }
        b2 = b0;
        a1 = -2.0 * c / a0;
        a2 = (1.0 - alpha) / a0;
    }
    double run(double x) noexcept {
        const double y = b0 * x + z1;
        z1 = b1 * x - a1 * y + z2;
        z2 = b2 * x - a2 * y;
        return y;
    }
    void flush() noexcept {
        if (std::fabs(z1) < 1e-25) z1 = 0.0;
        if (std::fabs(z2) < 1e-25) z2 = 0.0;
    }
};

class Recorder final : public SegmentedNode {
public:
    enum P : uint32_t { kLowcut, kHighcut, kDrive, kNoiseDb, kColor, kBandlimit, kCount };
    explicit Recorder(uint64_t seed) : SegmentedNode(kCount), seed_(seed) {}

protected:
    void on_reset() noexcept override {
        rng_.reseed(derive_seed(seed_, 0x726563ull));
        for (auto* b : {&hp1_, &hp2_, &lp1_, &lp2_}) b->z1 = b->z2 = 0.0;
        for (auto& b : bl_) b.z1 = b.z2 = 0.0;
        pink_.fill(0.0);
        brown_ = 0.0;
        update();
    }
    void on_parameter(uint32_t, double) noexcept override { update(); }
    void render(const NodeIO& io, uint32_t offset, uint32_t count) noexcept override {
        const float* in = input_channel(io, 0, 0);
        float* out = output_channel(io, 0, 0);
        if (out == nullptr) return;
        const int color = static_cast<int>(param(kColor));
        // Same noise density at every sample rate. White: sqrt(fs / 48k). Pink:
        // the fixed filter scales with fs and 1/f is self-similar, so nothing
        // to do. Brown: corner fixed in Hz (0.995 at 48 kHz = 38 Hz).
        const double ng = white_noise_gain(sample_rate());
        const double bp = std::pow(0.995, 48000.0 / sample_rate());
        const double bg = 20.0 * (1.0 - bp) * ng;
        for (uint32_t i = 0; i < count; ++i) {
            double x = in != nullptr ? static_cast<double>(in[offset + i]) : 0.0;
            if (drive_ > 0.0) x = std::tanh(x * drive_) / drive_;
            if (noise_ > 0.0) {
                const double w = static_cast<double>(rng_.next_bipolar());
                double n = ng * w;
                if (color == 1) {   // Paul Kellet's economy pink filter
                    pink_[0] = 0.99765 * pink_[0] + w * 0.0990460;
                    pink_[1] = 0.96300 * pink_[1] + w * 0.2965164;
                    pink_[2] = 0.57000 * pink_[2] + w * 1.0526913;
                    n = (pink_[0] + pink_[1] + pink_[2] + w * 0.1848) * 0.25;
                } else if (color == 2) {
                    brown_ = bp * brown_ + bg * w;
                    n = brown_;
                }
                x += noise_ * n;
            }
            x = hp2_.run(hp1_.run(x));
            if (lp_on_) x = lp2_.run(lp1_.run(x));
            if (bl_on_) for (auto& b : bl_) x = b.run(x);
            out[offset + i] = static_cast<float>(x);
        }
        for (auto* b : {&hp1_, &hp2_, &lp1_, &lp2_}) b->flush();
        for (auto& b : bl_) b.flush();
    }

private:
    void update() noexcept {
        const double sr = sample_rate();
        hp1_.highpass(param(kLowcut), sr);
        hp2_.highpass(param(kLowcut), sr);
        lp_on_ = param(kHighcut) < 0.45 * sr;
        lp1_.lowpass(param(kHighcut), sr);
        lp2_.lowpass(param(kHighcut), sr);
        bl_on_ = param(kBandlimit) < 0.45 * sr;
        static constexpr std::array<double, 4> kQ = {0.5098, 0.6013, 0.9000, 2.5629};   // 8th-order Butterworth sections
        for (size_t k = 0; k < 4; ++k) bl_[k].design(param(kBandlimit), sr, false, kQ[k]);
        drive_ = param(kDrive) <= 0.0 ? 0.0 : std::pow(10.0, param(kDrive) / 20.0);
        noise_ = param(kNoiseDb) <= -119.0 ? 0.0 : std::pow(10.0, param(kNoiseDb) / 20.0);
    }
    uint64_t seed_;
    Random rng_;
    Biquad hp1_, hp2_, lp1_, lp2_;
    std::array<Biquad, 4> bl_{};
    bool lp_on_ = false, bl_on_ = false;
    double drive_ = 0.0, noise_ = 0.0, brown_ = 0.0;
    std::array<double, 3> pink_{};
};

class Drift final : public SegmentedNode {
public:
    enum P : uint32_t { kRate, kDepth, kFlutterHz, kFlutterDb, kCount };
    explicit Drift(uint64_t seed) : SegmentedNode(kCount), seed_(seed) {}

protected:
    void on_reset() noexcept override {
        configure();
        for (size_t k = 0; k < 3; ++k) slow_[k].reset(derive_seed(seed_, 0x64726966ull + k));
        flutter_.reset(derive_seed(seed_, 0x666c7574ull));
    }
    void render(const NodeIO& io, uint32_t offset, uint32_t count) noexcept override {
        const float* in = input_channel(io, 0, 0);
        float* out = output_channel(io, 0, 0);
        if (out == nullptr) return;
        configure();
        const double depth = param(kDepth) / kDbPerNeper, flutter = param(kFlutterDb) / kDbPerNeper;
        const double var = depth * depth + flutter * flutter;
        for (uint32_t i = 0; i < count; ++i) {
            double m = 0.0;
            for (size_t k = 0; k < 3; ++k) m += kAmp[k] * slow_[k].next();
            // Fast flutter (5-30 Hz roughness: flames, rough surfaces, turbulence).
            const double f = flutter_.next();
            const double x = in != nullptr ? static_cast<double>(in[offset + i]) : 0.0;
            out[offset + i] = static_cast<float>(soft_ceiling(x * std::exp(depth * m + flutter * f - var)));
        }
    }

private:
    static constexpr std::array<double, 3> kMul = {1.0, 2.7, 7.3};
    // 1 : 0.55 : 0.3, scaled to a unit sum of squares.
    static constexpr std::array<double, 3> kAmp = {0.847392, 0.466066, 0.254218};
    void configure() noexcept {
        for (size_t k = 0; k < 3; ++k) slow_[k].configure(param(kRate) * kMul[k], sample_rate());
        flutter_.configure(param(kFlutterHz), sample_rate());
    }
    uint64_t seed_;
    std::array<SlowNoise, 3> slow_{};
    SlowNoise flutter_;
};

}  // namespace

NodeDescriptor make_recorder_descriptor() {
    NodeDescriptor d;
    d.type = "sf.effect.recorder";
    d.node_version = 1;
    d.label = "Recording chain";
    d.category = "effect";
    d.description = "Microphone / recorder: low cut, high-frequency roll-off, soft saturation, room tone + self noise.";
    d.ports = {audio_in("audio_in", 1), audio_out("audio_out", 1)};
    auto f = [](const char* id, const char* label, const char* unit, double def, double lo, double hi,
                const char* map = "linear", const char* desc = "") {
        return float_param(id, label, unit, def, lo, hi, map, 0.0, UpdateRate::Block, desc);
    };
    d.parameters = {
        f("lowcut_hz", "Low cut", "Hz", 30.0, 10.0, 400.0, "log"),
        f("highcut_hz", "High roll-off", "Hz", 16000.0, 1000.0, 24000.0, "log", "2nd-order low-pass; above 0.45 fs = off."),
        f("drive_db", "Saturation", "dB", 0.0, 0.0, 36.0, "linear", "Soft clipping of loud transients (0 = clean)."),
        f("noise_db", "Room noise", "dB", -120.0, -120.0, -20.0, "linear", "Room tone and self noise (-120 = off)."),
        enum_param("noise_color", "Noise colour", {"white", "pink", "brown"}, 1, false),
        f("bandlimit_hz", "Upper band limit", "Hz", 24000.0, 4000.0, 24000.0, "log",
          "Steep 48 dB/oct codec / sample-rate cut-off; >= 0.45 fs = off."),
    };
    d.factory = [](const NodeCreateContext& ctx) { return std::make_unique<Recorder>(ctx.node_seed); };
    return d;
}

NodeDescriptor make_drift_descriptor() {
    NodeDescriptor d;
    d.type = "sf.utility.drift";
    d.node_version = 1;
    d.label = "Intensity drift";
    d.category = "utility";
    d.description = "Slow random intensity variation (a source is never perfectly steady).";
    d.ports = {audio_in("audio_in", 1), audio_out("audio_out", 1)};
    d.parameters = {
        float_param("rate_hz", "Fluctuation rate", "Hz", 0.7, 0.02, 20.0, "log", 0.0, UpdateRate::Block),
        float_param("depth_db", "Fluctuation depth", "dB", 1.5, 0.0, 30.0, "linear", 0.0, UpdateRate::Block,
                    "Standard deviation of the slow level variation."),
        float_param("flutter_hz", "Flutter rate", "Hz", 12.0, 2.0, 60.0, "log", 0.0, UpdateRate::Block),
        float_param("flutter_db", "Flutter depth", "dB", 0.0, 0.0, 20.0, "linear", 0.0, UpdateRate::Block,
                    "Standard deviation of the fast random roughness on top of the slow drift."),
    };
    d.factory = [](const NodeCreateContext& ctx) { return std::make_unique<Drift>(ctx.node_seed); };
    return d;
}

}  // namespace sonoforge::dsp
