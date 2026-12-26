// Textures, tones and moving sources.
//
// sf.source.texture — statistical sound texture (after McDermott & Simoncelli,
//   "Sound texture perception via statistics of the auditory periphery",
//   Neuron 2011): what makes rustling paper, leaves, cloth, rain beds or a
//   distant crowd recognisable is the statistics of the band envelopes, not
//   any particular waveform. Each of 9 octave bands carries noise whose
//   envelope is log-normal: rms level (bandX_db), slow modulation whose level
//   has a standard deviation of mod_depth_db (mod_rate_hz), shared across bands
//   by `coherence` c - the mix c * common + (1 - c) * own is divided by
//   sqrt(c^2 + (1 - c)^2), so the depth does not depend on c - plus a sparse
//   layer of grains (density, length, level; added in power, as independent
//   events are) that sets the kurtosis / crackliness. `drift` slowly tilts the
//   spectrum: at 1 the outermost bands (4 octaves from 1 kHz) wander by 6 dB
//   (std) in opposite directions.
//
// sf.source.tone — band-limited oscillators (sine, saw, square via polyBLEP)
//   and mains hum / buzz (50/60 Hz harmonics; buzz = rectified, rich in odd
//   and even harmonics plus arcing noise). The mains really is steady: grid
//   frequency has a std of ~0.02 Hz and moves over tens of seconds, the voltage
//   flickers by ~0.15 dB. Only the arcing is erratic: every half cycle strikes
//   differently (3 dB). `mains_wander` scales these (0 = perfect).
//
// sf.effect.motion — a source passing the listener: position x = v (t - t0)
//   at closest distance d. The signal is read from a delay line at
//   t - r(t)/c (true Doppler shift), scaled by d / r, low-passed by air
//   absorption over r and panned by azimuth (equal power). t0 = pass_time_s
//   after the last trigger (or after the start).
//   At the start the listener should hear what the source emitted r0 / c ago,
//   before the input existed. With `running` = 1 (a source that was already
//   sounding: engine, siren) that gap is filled from the input itself, read at
//   the correct Doppler rate from a shorter delay; because the true delay
//   shrinks while the source approaches, the read head catches up with the
//   input after t_gap c / v and is then cross-faded further back - to the true
//   delay as soon as the line holds enough signal. With 0 the start is silent
//   for r0 / c, which is right for a single event heard from afar.

#include <algorithm>
#include <array>
#include <cmath>
#include <string>
#include <vector>

#include "native_nodes.hpp"
#include "node_base.hpp"
#include "physics_core.hpp"
#include "slow_noise.hpp"
#include "sonoforge/random.hpp"

namespace sonoforge::dsp {
namespace {

using physics::Svf;
constexpr int kTexBands = 9;
constexpr std::array<double, kTexBands> kTexHz = {63, 125, 250, 500, 1000, 2000, 4000, 8000, 16000};
constexpr std::array<const char*, kTexBands> kTexNames = {"63", "125", "250", "500", "1k", "2k", "4k", "8k", "16k"};

// =====================================================================
class Texture final : public SegmentedNode {
public:
    enum G : uint32_t { kModRate, kModDepth, kCoherence, kDensity, kGrainMs, kGrainDb, kDrift, kGainDb, kBand0, kCount = kBand0 + kTexBands };
    explicit Texture(uint64_t seed) : SegmentedNode(kCount), seed_(seed) {}

protected:
    void on_reset() noexcept override {
        rng_.reseed(derive_seed(seed_, 0x74657874ull));
        configure_modulators();
        common_.reset(derive_seed(seed_, 0x6d6f64ull));
        drift_.reset(derive_seed(seed_, 0x6472ull));
        for (int k = 0; k < kTexBands; ++k) {
            auto& b = bands_[static_cast<size_t>(k)];
            b = Band{};
            b.filt.set(kTexHz[static_cast<size_t>(k)], 1.41, sample_rate());
            b.mod.configure(param(kModRate), sample_rate());
            b.mod.reset(derive_seed(seed_, 0x6d6f6400ull + static_cast<uint64_t>(k) + 1));
        }
        clock_ = 0;
    }
    void render(const NodeIO& io, uint32_t offset, uint32_t count) noexcept override {
        float* out = output_channel(io, 0, 0);
        if (out == nullptr) return;
        const double sr = sample_rate();
        configure_modulators();
        const double ng = white_noise_gain(sr);
        const double coh = param(kCoherence);
        const double mix = 1.0 / std::sqrt(coh * coh + (1.0 - coh) * (1.0 - coh));
        const double own = param(kModDepth) * (1.0 - coh) * mix, shared = param(kModDepth) * coh * mix;   // dB
        const double p_grain = param(kDensity) / sr / kTexBands;
        const double gdecay = std::exp(-2.0 / (std::max(0.1, param(kGrainMs)) / 1000.0 * sr));
        const double ggain = std::pow(10.0, param(kGrainDb) / 20.0);
        const double gain = std::pow(10.0, param(kGainDb) / 20.0);
        std::array<double, kTexBands> lvl{};
        for (int k = 0; k < kTexBands; ++k) {
            const double db = param(kBand0 + static_cast<uint32_t>(k));
            lvl[static_cast<size_t>(k)] = db <= -79.0 || kTexHz[static_cast<size_t>(k)] >= 0.45 * sr ? 0.0 : std::pow(10.0, db / 20.0);
        }
        for (uint32_t i = 0; i < count; ++i) {
            const double common = common_.next(), tilt = drift_.next();   // unit rms
            double y = 0.0;
            for (int k = 0; k < kTexBands; ++k) {
                auto& b = bands_[static_cast<size_t>(k)];
                const double w = static_cast<double>(rng_.next_bipolar());
                if (lvl[static_cast<size_t>(k)] <= 0.0) continue;
                // Level of this band (dB) and its variance -> log-normal gain of rms 1.
                const double slope = 6.0 * param(kDrift) * (k - 4) / 4.0;
                const double level = (shared * common + own * b.mod.next() + slope * tilt) / kDbPerNeper;
                const double var = (shared * shared + own * own + slope * slope) / (kDbPerNeper * kDbPerNeper);
                if (rng_.next_unit() < p_grain) {
                    const double g = ggain * (0.3 + rng_.next_unit());
                    b.grain += g * g;
                }
                const double env = std::sqrt(std::exp(2.0 * (level - var)) + b.grain);
                b.grain *= gdecay;
                y += lvl[static_cast<size_t>(k)] * env * b.filt.band(ng * w) * 2.0;
            }
            out[offset + i] = static_cast<float>(soft_ceiling(y * gain));
            ++clock_;
        }
        for (auto& b : bands_) b.filt.flush();
    }

private:
    struct Band {
        Svf filt;
        SlowNoise mod;
        double grain = 0.0;   // summed grain power
    };
    void configure_modulators() noexcept {
        common_.configure(param(kModRate), sample_rate());
        drift_.configure(0.05, sample_rate());
        for (auto& b : bands_) b.mod.configure(param(kModRate), sample_rate());
    }
    uint64_t seed_;
    Random rng_;
    std::array<Band, kTexBands> bands_{};
    SlowNoise common_, drift_;
    uint64_t clock_ = 0;
};

// =====================================================================
class Tone final : public SegmentedNode {
public:
    enum P : uint32_t { kWave, kFreq, kLevel, kMains, kNoise, kWander, kCount };
    explicit Tone(uint64_t seed) : SegmentedNode(kCount), seed_(seed) {}

protected:
    bool on_prepare() override {
        freq_.configure(sample_rate(), 5.0);
        level_.configure(sample_rate(), 10.0);
        return true;
    }
    void on_reset() noexcept override {
        phase_ = 0.0;
        rng_.reseed(derive_seed(seed_, 0x746f6e65ull));
        strike_.reseed(derive_seed(seed_, 0x617263ull));
        grid_.configure(0.05, sample_rate());
        grid_.reset(derive_seed(seed_, 0x67726964ull));
        flicker_.configure(0.7, sample_rate());
        flicker_.reset(derive_seed(seed_, 0x666c6963ull));
        half_ = -1;
        arc_gain_ = 1.0;
        freq_.reset(param(kFreq));
        level_.reset(param(kLevel));
        arc_.set(3000.0, 0.8, sample_rate());
        arc_.ic1 = arc_.ic2 = 0.0;
    }
    void on_parameter(uint32_t i, double v) noexcept override {
        if (i == kFreq) freq_.set_target(v);
        else if (i == kLevel) level_.set_target(v);
    }
    static double blep(double t, double dt) noexcept {   // polyBLEP residual
        if (t < dt) {
            t /= dt;
            return t + t - t * t - 1.0;
        }
        if (t > 1.0 - dt) {
            t = (t - 1.0) / dt;
            return t * t + t + t + 1.0;
        }
        return 0.0;
    }
    void render(const NodeIO& io, uint32_t offset, uint32_t count) noexcept override {
        float* out = output_channel(io, 0, 0);
        if (out == nullptr) return;
        const double sr = sample_rate();
        const int wave = static_cast<int>(param(kWave));
        const double noise = param(kNoise);
        const double wander = param(kWander);
        const double ng = white_noise_gain(sr);
        for (uint32_t i = 0; i < count; ++i) {
            const double f = wave >= 3 ? param(kMains) + 0.02 * wander * grid_.next() : freq_.next();
            const double dt = std::min(0.49, f / sr);
            double y = 0.0;
            switch (wave) {
                case 0: y = std::sin(kTwoPi * phase_); break;
                case 1: y = 2.0 * phase_ - 1.0 - blep(phase_, dt); break;
                case 2: {
                    y = phase_ < 0.5 ? 1.0 : -1.0;
                    y += blep(phase_, dt);
                    double t2 = phase_ + 0.5;
                    t2 -= std::floor(t2);
                    y -= blep(t2, dt);
                    break;
                }
                case 3: {   // hum: mains fundamental + 2nd/3rd (transformer magnetostriction is at 2f)
                    y = 0.4 * std::sin(kTwoPi * phase_) + 0.8 * std::sin(2.0 * kTwoPi * phase_) +
                        0.25 * std::sin(3.0 * kTwoPi * phase_) + 0.1 * std::sin(4.0 * kTwoPi * phase_);
                    break;
                }
                default: {  // buzz: full-wave rectified sine (all even harmonics) + arcing crackle
                    y = std::fabs(std::sin(kTwoPi * phase_)) * 2.0 - 1.27;
                    const double w = ng * static_cast<double>(rng_.next_bipolar());
                    const int half = phase_ < 0.5 ? 0 : 1;
                    if (half != half_) {   // the arc re-strikes every half cycle
                        half_ = half;
                        arc_gain_ = lognormal_gain(3.0 * wander, next_gaussian(strike_));
                    }
                    y += noise * arc_gain_ * std::pow(std::fabs(std::sin(kTwoPi * phase_)), 8.0) * arc_.band(w) * 3.0;
                    break;
                }
            }
            if (wave < 4 && noise > 0.0) y += noise * 0.3 * ng * static_cast<double>(rng_.next_bipolar());
            if (wave >= 3) y *= lognormal_gain(0.15 * wander, flicker_.next());
            out[offset + i] = static_cast<float>(y * (wave >= 3 ? param(kLevel) : level_.next()));
            phase_ += f / sr;
            phase_ -= std::floor(phase_);
        }
        arc_.flush();
    }

private:
    uint64_t seed_;
    Random rng_, strike_;
    SlowNoise grid_, flicker_;
    int half_ = -1;
    double arc_gain_ = 1.0;
    double phase_ = 0.0;
    LinearSmoother freq_, level_;
    Svf arc_;
};

// =====================================================================
class Motion final : public SegmentedNode {
public:
    enum P : uint32_t { kSpeed, kClosest, kPassTime, kDirection, kDoppler, kAir, kRunning, kCount };
    static constexpr double kMaxDist = 600.0;
    Motion() : SegmentedNode(kCount) {}

protected:
    bool on_prepare() override {
        buf_.assign(static_cast<size_t>(kMaxDist / 343.0 * sample_rate()) + 8, 0.0);
        return true;
    }
    void on_reset() noexcept override {
        std::fill(buf_.begin(), buf_.end(), 0.0);
        pos_ = 0;
        filled_ = 0;
        t_ = 0.0;
        t0_ = param(kPassTime);
        lpl_ = lpr_ = last_ = 0.0;
        main_ = old_ = Head{};
        fade_ = 0;
        started_ = false;
        exact_ = true;
    }
    void on_trigger(uint32_t, uint64_t) noexcept override {
        const double t0 = t_ + param(kPassTime);
        if (started_ && t0 != t0_) {   // the source jumps: cross-fade from its old place
            old_ = main_;
            old_.frozen = true;
            fade_len_ = fade_ = fade_samples(0.01);
            main_.delay = -1.0;
        }
        t0_ = t0;
    }
    void render(const NodeIO& io, uint32_t offset, uint32_t count) noexcept override {
        const float* in = input_channel(io, 0, 0);
        float* left = output_channel(io, 0, 0);
        float* right = output_channel(io, 0, 1);
        if (left == nullptr || right == nullptr) return;
        const double sr = sample_rate();
        const size_t n = buf_.size();
        const double v = param(kSpeed) * (static_cast<int>(param(kDirection)) == 0 ? 1.0 : -1.0);
        const double d = std::max(0.2, param(kClosest));
        const bool doppler = param(kDoppler) > 0.5;
        const bool running = param(kRunning) > 0.5;
        for (uint32_t i = 0; i < count; ++i) {
            buf_[pos_] = in != nullptr ? static_cast<double>(in[offset + i]) : 0.0;
            const double x = std::clamp(v * (t_ - t0_), -kMaxDist, kMaxDist);
            const double r = std::min(kMaxDist * 0.98, std::sqrt(x * x + d * d));
            const double truth = doppler ? r / 343.0 * sr : 0.0;   // propagation delay (samples)
            follow(truth, running, sr);
            const double g = d / r;
            const double az = std::atan2(x, d);   // -pi/2 (left) .. pi/2 (right)
            const double p = 0.25 * kPi * (1.0 + az / (0.5 * kPi));
            main_.left = g * std::cos(p) * 1.41421356;
            main_.right = g * std::sin(p) * 1.41421356;
            double l = read(main_.delay) * main_.left, rt = read(main_.delay) * main_.right;
            if (fade_ > 0) {
                if (!old_.frozen) {
                    old_.left = main_.left;
                    old_.right = main_.right;
                }
                // Equal-power: the two reads are different stretches of sound.
                const double u = 0.5 * kPi * static_cast<double>(fade_) / static_cast<double>(fade_len_ + 1);
                const double a = std::cos(u), b = std::sin(u), o = read(old_.delay);
                l = a * l + b * o * old_.left;
                rt = a * rt + b * o * old_.right;
                --fade_;
            }
            // Air absorption: one-pole whose cutoff falls with distance.
            const double fc = std::clamp(20000.0 / (1.0 + param(kAir) * r / 60.0), 200.0, 0.45 * sr);
            const double al = 1.0 - std::exp(-kTwoPi * fc / sr);
            lpl_ += al * (l - lpl_);
            lpr_ += al * (rt - lpr_);
            left[offset + i] = static_cast<float>(lpl_);
            right[offset + i] = static_cast<float>(lpr_);
            pos_ = (pos_ + 1) % n;
            filled_ = std::min(filled_ + 1, n);
            t_ += 1.0 / sr;
        }
        if (std::fabs(lpl_) < 1e-25) lpl_ = 0.0;
        if (std::fabs(lpr_) < 1e-25) lpr_ = 0.0;
    }

private:
    struct Head {
        double delay = 0.0;   // samples behind the newest input
        double left = 0.0, right = 0.0;
        bool frozen = false;  // keeps its delay and gains (source has jumped)
    };
    uint32_t fade_samples(double seconds) const noexcept {
        return std::max<uint32_t>(1, static_cast<uint32_t>(seconds * sample_rate()));
    }
    double read(double delay) const noexcept {
        const size_t n = buf_.size();
        const double dl = std::clamp(delay, 0.0, static_cast<double>(n - 2));
        const auto k = static_cast<size_t>(dl);
        const double fr = dl - static_cast<double>(k);
        const double a = buf_[(pos_ + n - k) % n], b = buf_[(pos_ + n - k - 1) % n];
        return a + fr * (b - a);
    }
    // Moves the read heads to this sample's delays.
    void follow(double truth, bool running, double sr) noexcept {
        const double have = static_cast<double>(filled_);   // samples of history
        if (!started_ || main_.delay < 0.0) {
            started_ = true;
            exact_ = !running || truth <= have;
            main_.delay = exact_ ? truth : 0.0;
            last_ = truth;
            return;
        }
        const double step = truth - last_;
        last_ = truth;
        if (fade_ > 0 && !old_.frozen) old_.delay = std::max(0.0, old_.delay + step);
        if (exact_) {
            main_.delay = truth;
            return;
        }
        // Start-up: the head moves at the right Doppler rate. When it is about
        // to run into the newest input (within one fade), splice back.
        main_.delay += step;
        const double fade = std::min(0.01 * sr, 0.5 * have);
        if (main_.delay <= std::max(1.0, -step * (fade + 2.0)) && have >= 0.005 * sr && fade_ == 0 && step < 0.0) {
            old_ = main_;
            old_.delay = std::max(0.0, main_.delay);
            old_.frozen = false;
            exact_ = truth <= have;
            main_.delay = exact_ ? truth : have;
            fade_len_ = fade_ = std::max<uint32_t>(1, static_cast<uint32_t>(fade));
        }
        main_.delay = std::max(0.0, main_.delay);
    }

    std::vector<double> buf_;
    size_t pos_ = 0, filled_ = 0;
    double t_ = 0.0, t0_ = 0.0, lpl_ = 0.0, lpr_ = 0.0, last_ = 0.0;
    Head main_, old_;
    uint32_t fade_ = 0, fade_len_ = 1;
    bool started_ = false, exact_ = true;
};

}  // namespace

NodeDescriptor make_texture_descriptor() {
    NodeDescriptor d;
    d.type = "sf.source.texture";
    d.node_version = 1;
    d.label = "Sound Texture";
    d.category = "source";
    d.description = "Statistical texture: 9 octave bands with log-normal envelope modulation and sparse grains "
                    "(rustling, cloth, leaves, rain beds, murmurs).";
    d.ports = {audio_out("audio_out", 1)};
    auto f = [](const char* id, const char* label, const char* unit, double def, double lo, double hi,
                const char* map = "linear", const char* desc = "") {
        return float_param(id, label, unit, def, lo, hi, map, 0.0, UpdateRate::Block, desc);
    };
    d.parameters = {
        f("mod_rate_hz", "Modulation rate", "Hz", 6.0, 0.05, 200.0, "log", "How fast the band envelopes fluctuate."),
        f("mod_depth_db", "Modulation depth", "dB", 2.5, 0.0, 40.0, "linear", "Standard deviation of each band's level."),
        f("coherence", "Band coherence", "ratio", 0.5, 0.0, 1.0, "linear", "1 = all bands swell together (common fate)."),
        f("grain_density", "Grain density", "1/s", 30.0, 0.0, 20000.0, "log", "Sparse events (crackle, rustle) per second."),
        f("grain_ms", "Grain length", "ms", 3.0, 0.1, 200.0, "log"),
        f("grain_db", "Grain level", "dB", 6.0, -40.0, 30.0),
        f("drift", "Spectral drift", "normalized", 0.2, 0.0, 1.0, "linear", "Slow random tilt; 1 = 6 dB std at the outermost bands."),
        f("gain_db", "Gain", "dB", 0.0, -60.0, 40.0),
    };
    for (int k = 0; k < kTexBands; ++k) {
        d.parameters.push_back(float_param(std::string("band") + kTexNames[static_cast<size_t>(k)] + "_db",
                                           std::string(kTexNames[static_cast<size_t>(k)]) + " Hz", "dB",
                                           k >= 3 && k <= 7 ? -12.0 : -80.0, -80.0, 12.0, "linear", 0.0, UpdateRate::Block,
                                           "-80 = band off"));
    }
    d.factory = [](const NodeCreateContext& ctx) { return std::make_unique<Texture>(ctx.node_seed); };
    return d;
}

NodeDescriptor make_tone_descriptor() {
    NodeDescriptor d;
    d.type = "sf.source.tone";
    d.node_version = 1;
    d.label = "Tone / Hum";
    d.category = "source";
    d.description = "Band-limited oscillator (sine, saw, square) or electrical hum / buzz at mains frequency.";
    d.ports = {audio_out("audio_out", 1)};
    d.parameters = {
        enum_param("waveform", "Waveform", {"sine", "saw", "square", "hum", "buzz"}, 0, false),
        float_param("frequency_hz", "Frequency", "Hz", 440.0, 1.0, 20000.0, "log", 5.0, UpdateRate::Sample),
        float_param("level", "Level", "normalized", 0.3, 0.0, 1.0, "linear", 10.0, UpdateRate::Sample),
        float_param("mains_hz", "Mains frequency", "Hz", 50.0, 40.0, 70.0, "linear", 0.0, UpdateRate::Block, "hum / buzz: 50 or 60 Hz."),
        float_param("noise", "Noise / arc", "normalized", 0.0, 0.0, 1.0, "linear", 0.0, UpdateRate::Block),
        float_param("mains_wander", "Mains wander", "ratio", 1.0, 0.0, 10.0, "linear", 0.0, UpdateRate::Block,
                    "hum / buzz: 1 = a real grid (0.02 Hz, 0.15 dB; arcs differ by 3 dB per half cycle), 0 = perfect."),
    };
    d.factory = [](const NodeCreateContext& ctx) { return std::make_unique<Tone>(ctx.node_seed); };
    return d;
}

NodeDescriptor make_motion_descriptor() {
    NodeDescriptor d;
    d.type = "sf.effect.motion";
    d.node_version = 1;
    d.label = "Pass-by motion";
    d.category = "effect";
    d.description = "Moving source: Doppler (variable delay), 1/r, air absorption and pan for a pass-by.";
    d.ports = {event_in("trigger"), audio_in("audio_in", 1), audio_out("audio_out", 2)};
    auto f = [](const char* id, const char* label, const char* unit, double def, double lo, double hi,
                const char* map = "linear", const char* desc = "") {
        return float_param(id, label, unit, def, lo, hi, map, 0.0, UpdateRate::Block, desc);
    };
    d.parameters = {
        f("speed_mps", "Speed", "m/s", 20.0, 0.0, 120.0),
        f("closest_m", "Closest distance", "m", 8.0, 0.2, 200.0, "log"),
        f("pass_time_s", "Time of passing", "s", 3.0, 0.0, 60.0, "linear", "Time of closest approach after the start / last trigger."),
        enum_param("direction", "Direction", {"left_to_right", "right_to_left"}, 0, false),
        f("doppler", "Doppler", "bool", 1.0, 0.0, 1.0, "linear", "1 = on"),
        f("air", "Air absorption", "ratio", 1.0, 0.0, 4.0),
        f("running", "Already sounding", "bool", 1.0, 0.0, 1.0, "linear",
          "1 = the source was already sounding: no silence while its first sound travels to the listener; 0 = physical silence."),
    };
    d.factory = [](const NodeCreateContext&) { return std::make_unique<Motion>(); };
    return d;
}

}  // namespace sonoforge::dsp
