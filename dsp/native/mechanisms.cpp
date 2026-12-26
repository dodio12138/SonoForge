// Sound mechanisms beyond impact (design doc §4.1):
//
//   sf.excitation.friction  — 摩擦：stick-slip clicks + scrape noise driven by
//                             speed / pressure (automate them for gestures)
//   sf.source.wind          — 气流：gusting broadband noise + resonant whistle
//   sf.source.crackle       — 气流/燃烧：Poisson crackles and pops (fire, embers)
//   sf.excitation.periodic  — 周期运动：clocked contact pulses with jitter,
//                             accents and swing (gears, clocks, machines);
//                             each hit can be a cluster of micro-contacts
//                             (escapement unlock + drop, gear-train rattle)
//
// All nodes are seeded from the node seed, sample-accurate and independent of
// the processing block size.
//
// Levels across sample rates: sf.source.* are signals, so their noise keeps its
// density (sqrt(fs / 48k)). sf.excitation.* follow the convention of the
// resonators they drive (sf.resonator.modal: an impulse of *sum* J rings at
// amplitude J): pulses have a fixed sum over their samples, and noise - whose
// sum over a fixed time grows as sqrt(fs) - is scaled by sqrt(48k / fs).

#include <algorithm>
#include <array>
#include <cmath>

#include "native_nodes.hpp"
#include "node_base.hpp"
#include "slow_noise.hpp"
#include "sonoforge/random.hpp"

namespace sonoforge::dsp {
namespace {

// Minimal TPT state-variable filter used inside the mechanism nodes.
struct Svf {
    double ic1 = 0.0, ic2 = 0.0, a1 = 0.0, a2 = 0.0, a3 = 0.0, k = 1.0;
    void set(double fc, double q, double sr) noexcept {
        const double g = std::tan(kPi * std::clamp(fc, 10.0, 0.49 * sr) / sr);
        k = 1.0 / q;
        a1 = 1.0 / (1.0 + g * (g + k));
        a2 = g * a1;
        a3 = g * a2;
    }
    // Returns {low, band}.
    std::pair<double, double> tick(double v0) noexcept {
        const double v3 = v0 - ic2;
        const double v1 = a1 * ic1 + a2 * v3;
        const double v2 = ic2 + a2 * ic1 + a3 * v3;
        ic1 = 2.0 * v1 - ic1;
        ic2 = 2.0 * v2 - ic2;
        return {v2, v1};
    }
    void flush() noexcept {
        if (std::fabs(ic1) < 1e-25) ic1 = 0.0;
        if (std::fabs(ic2) < 1e-25) ic2 = 0.0;
    }
};

double one_pole_coef(double fc, double sr) noexcept {
    return 1.0 - std::exp(-kTwoPi * std::clamp(fc, 1.0, 0.49 * sr) / sr);
}

// =====================================================================
// sf.excitation.friction
// =====================================================================
class Friction final : public SegmentedNode {
public:
    enum Param : uint32_t { kSpeed, kPressure, kRoughness, kGrain, kBrightness, kParamCount };
    explicit Friction(uint64_t seed) : SegmentedNode(kParamCount), seed_(seed) {}

protected:
    bool on_prepare() override {
        speed_.configure(sample_rate(), 15.0);
        pressure_.configure(sample_rate(), 15.0);
        return true;
    }
    void on_reset() noexcept override {
        rng_.reseed(seed_);
        speed_.reset(param(kSpeed));
        pressure_.reset(param(kPressure));
        countdown_ = 0.0;
        lp_ = 0.0;
        update_tone();
    }
    void on_parameter(uint32_t index, double value) noexcept override {
        if (index == kSpeed) speed_.set_target(value);
        else if (index == kPressure) pressure_.set_target(value);
        else update_tone();
    }
    void render(const NodeIO& io, uint32_t offset, uint32_t count) noexcept override {
        float* out = output_channel(io, 0, 0);
        if (out == nullptr) return;
        const double sr = sample_rate();
        const double roughness = param(kRoughness);
        const double grain = param(kGrain);
        const double ng = 1.0 / white_noise_gain(sr);   // excitation convention, see above
        for (uint32_t i = 0; i < count; ++i) {
            const double speed = speed_.next();
            const double pressure = pressure_.next();
            double x = 0.0;
            if (speed > 1e-4 && pressure > 1e-4) {
                // Stick-slip: slip rate grows exponentially with speed (5 Hz .. 2 kHz).
                const double rate = 5.0 * std::pow(400.0, speed);
                const bool slip = countdown_ <= 0.0;
                countdown_ -= 1.0;
                if (slip) {
                    const double jitter = std::exp(roughness * 1.4 * (rng_.next_unit() - 0.5));
                    countdown_ += std::max(1.0, sr / rate * jitter);
                    // Normalised so dense slip trains do not pile up in resonators.
                    const double amp = pressure * (0.4 + 0.6 * rng_.next_unit()) / std::sqrt(std::max(1.0, rate / 40.0));
                    x += grain * amp;
                }
                x += (1.0 - grain) * pressure * std::sqrt(speed) * 0.25 * ng * static_cast<double>(rng_.next_bipolar());
            } else {
                countdown_ = 0.0;
            }
            lp_ += lp_coef_ * (x - lp_);
            out[offset + i] = static_cast<float>(lp_);
        }
    }

private:
    void update_tone() noexcept {
        lp_coef_ = one_pole_coef(std::min(0.45 * sample_rate(), 300.0 * std::pow(21600.0 / 300.0, param(kBrightness))), sample_rate());
    }
    uint64_t seed_;
    Random rng_;
    LinearSmoother speed_, pressure_;
    double countdown_ = 0.0;
    double lp_ = 0.0;
    double lp_coef_ = 1.0;
};

// =====================================================================
// sf.source.wind
// =====================================================================
class Wind final : public SegmentedNode {
public:
    enum Param : uint32_t { kIntensity, kGustiness, kGustRate, kPitch, kWhistle, kBrightness, kSpectrum, kSlope, kCorner, kTurbulence, kParamCount };
    static constexpr int kPoles = 12;
    explicit Wind(uint64_t seed) : SegmentedNode(kParamCount), seed_(seed) {}

protected:
    bool on_prepare() override {
        intensity_.configure(sample_rate(), 30.0);
        return true;
    }
    void on_reset() noexcept override {
        rng_.reseed(seed_);
        intensity_.reset(param(kIntensity));
        // Start somewhere inside a gust, not always at the average.
        gust_from_ = 1.0 - param(kGustiness) * rng_.next_unit();
        gust_to_ = 1.0 - param(kGustiness) * rng_.next_unit();
        gust_len_ = std::max(16.0, sample_rate() / param(kGustRate) * (0.5 + rng_.next_unit()));
        gust_pos_ = std::floor(gust_len_ * rng_.next_unit());
        turb_.configure(2.0, sample_rate());
        turb_.reset(derive_seed(seed_, 0x74757262ull));
        broad_ = Svf{};
        whistle_ = Svf{};
        corner_ = Svf{};
        control_ = 0;
        pole_state_.fill(0.0);
        compute_poles();
    }
    void on_parameter(uint32_t index, double value) noexcept override {
        if (index == kIntensity) intensity_.set_target(value);
        if (index == kSlope) compute_poles();
    }
    void compute_poles() noexcept {
        // Power-law ("relaxation process") noise: one-pole low-passes with
        // log-spaced corners 10 Hz .. 20 kHz and gains f_k^(-a/2) sum to a
        // spectrum ~ f^-a between the corners (a in [0, 2): 0 .. -6 dB/oct).
        const double a = std::clamp(-param(kSlope) / 3.0103, 0.0, 1.95);
        double norm = 0.0;
        for (int k = 0; k < kPoles; ++k) {
            const double fk = 10.0 * std::pow(2000.0, static_cast<double>(k) / (kPoles - 1));
            pole_coef_[static_cast<size_t>(k)] = 1.0 - std::exp(-kTwoPi * std::min(fk, 0.45 * sample_rate()) / sample_rate());
            pole_gain_[static_cast<size_t>(k)] = std::pow(fk / 1000.0, -0.5 * a) * std::sqrt(fk / 1000.0);
            norm += pole_gain_[static_cast<size_t>(k)] * pole_gain_[static_cast<size_t>(k)];
        }
        for (auto& g : pole_gain_) g /= std::sqrt(norm);
    }
    void render(const NodeIO& io, uint32_t offset, uint32_t count) noexcept override {
        float* out = output_channel(io, 0, 0);
        if (out == nullptr) return;
        const double sr = sample_rate();
        const double gustiness = param(kGustiness);
        const double whistle = param(kWhistle);
        const double ng = white_noise_gain(sr);
        const double turb = param(kTurbulence);
        for (uint32_t i = 0; i < count; ++i) {
            // Gust envelope: cosine-interpolated random targets.
            if (gust_pos_ >= gust_len_) {
                gust_from_ = gust_to_;
                gust_to_ = 1.0 - gustiness * rng_.next_unit();
                const double period = 1.0 / param(kGustRate);
                gust_len_ = std::max(16.0, sr * period * (0.5 + rng_.next_unit()));
                gust_pos_ = 0.0;
            }
            const double t = gust_pos_ / gust_len_;
            const double g = gust_from_ + (gust_to_ - gust_from_) * (0.5 - 0.5 * std::cos(kPi * t));
            gust_pos_ += 1.0;
            // Filter coefficients follow the gust every 32 samples (counted in
            // absolute samples, so block size does not matter).
            if (control_++ % 32 == 0) {
                broad_.set(250.0 + (6000.0 * param(kBrightness) + 400.0) * g, 0.6, sr);
                // Turbulence: the corner (where the spectrum steepens further)
                // rises with the gust's wind speed.
                corner_.set(std::min(param(kCorner) * (0.5 + g), 0.45 * sr), 0.6, sr);
                const double fc = std::min(param(kPitch) * (0.75 + 0.5 * g), 0.45 * sr);
                const double q = 6.0 + 20.0 * whistle;
                whistle_.set(fc, q, sr);
                // k * band has unity peak gain; white noise (rms 0.577) through it has
                // rms ~ 0.577 * sqrt(pi * fc / (q * sr)). Normalise to rms ~0.22.
                whistle_gain_ = whistle_.k * 0.22 / (0.577 * std::sqrt(kPi * fc / (q * sr)));
            }
            const double n = static_cast<double>(rng_.next_bipolar());
            double low;
            if (static_cast<int>(param(kSpectrum)) == 1) {
                double pl = 0.0;
                for (int k = 0; k < kPoles; ++k) {
                    auto& st = pole_state_[static_cast<size_t>(k)];
                    st += pole_coef_[static_cast<size_t>(k)] * (ng * n - st);
                    pl += pole_gain_[static_cast<size_t>(k)] * st;
                }
                low = corner_.tick(pl * 6.0).first;
            } else {
                low = broad_.tick(ng * n).first;
            }
            const double band = whistle_.tick(n).second * whistle_gain_;
            const double eddy = turb_.next();   // eddies faster than the gusts
            const double y = intensity_.next() * g * (turb > 0.0 ? lognormal_gain(turb, eddy) : 1.0) *
                             ((1.0 - whistle) * low * 0.9 + whistle * band);
            out[offset + i] = static_cast<float>(y);
        }
        broad_.flush();
        whistle_.flush();
        corner_.flush();
    }

private:
    uint64_t seed_;
    Random rng_;
    LinearSmoother intensity_;
    double gust_from_ = 1.0, gust_to_ = 1.0, gust_pos_ = 0.0, gust_len_ = 1.0;
    Svf broad_, whistle_, corner_;
    double whistle_gain_ = 1.0;
    Unsteadiness turb_;
    uint64_t control_ = 0;
    std::array<double, kPoles> pole_state_{}, pole_coef_{}, pole_gain_{};
};

// =====================================================================
// sf.source.crackle
// =====================================================================
class Crackle final : public SegmentedNode {
public:
    enum Param : uint32_t { kDensity, kIntensity, kSize, kBrightness, kBurst, kParamCount };
    explicit Crackle(uint64_t seed) : SegmentedNode(kParamCount), seed_(seed) {}

protected:
    void on_reset() noexcept override {
        rng_.reseed(seed_);
        for (auto& v : voices_) v = Voice{};
        next_voice_ = 0;
        burst_.configure(1.0, sample_rate());
        burst_.reset(derive_seed(seed_, 0x6275727374ull));
    }
    void render(const NodeIO& io, uint32_t offset, uint32_t count) noexcept override {
        float* out = output_channel(io, 0, 0);
        if (out == nullptr) return;
        const double sr = sample_rate();
        const double p = param(kDensity) / sr;  // Poisson probability per sample
        const double burst = param(kBurst);
        const double ng = white_noise_gain(sr);
        const double intensity = param(kIntensity);
        for (uint32_t i = 0; i < count; ++i) {
            // A fire crackles in bursts: the rate itself wanders (~1 Hz).
            const double b = burst_.next();
            if (rng_.next_unit() < (burst > 0.0 ? p * lognormal_rate(burst, b) : p)) spawn(sr);
            double y = 0.0;
            for (auto& v : voices_) {
                if (v.env <= 1e-4) continue;
                const double n = ng * static_cast<double>(rng_.next_bipolar());
                // One-pole high-pass (TPT, so unity up to Nyquist at any rate): crisp pops.
                const double d = (n - v.lp) * v.lp_coef, low = v.lp + d;
                v.lp = low + d;
                y += v.env * (n - low);
                v.env *= v.decay;
            }
            out[offset + i] = static_cast<float>(intensity * y);
        }
    }

private:
    struct Voice {
        double env = 0.0, decay = 0.0, lp = 0.0, lp_coef = 0.0;
    };
    void spawn(double sr) noexcept {
        Voice& v = voices_[next_voice_];
        next_voice_ = (next_voice_ + 1) % voices_.size();
        const double r = rng_.next_unit();
        v.env = 0.15 + 0.85 * r * r * r;  // mostly small crackles, occasional big pops
        const double size_ms = param(kSize) * (0.5 + rng_.next_unit());
        v.decay = std::exp(-6.907755278982137 / std::max(1.0, size_ms * sr / 1000.0));
        const double bright = param(kBrightness) * (0.6 + 0.4 * rng_.next_unit());
        const double g = std::tan(kPi * std::min(0.45, (200.0 + 6000.0 * (1.0 - bright)) / sr));
        v.lp_coef = g / (1.0 + g);
        v.lp = 0.0;
    }
    uint64_t seed_;
    Random rng_;
    std::array<Voice, 12> voices_{};
    size_t next_voice_ = 0;
    SlowNoise burst_;
};

// =====================================================================
// sf.excitation.periodic
// =====================================================================
class Periodic final : public SegmentedNode {
public:
    enum Param : uint32_t { kRate, kJitter, kAccentEvery, kAccentGain, kSwing, kEnergy, kContactMs, kNoiseMix,
                            kCluster, kClusterMs, kClusterShape, kParamCount };
    static constexpr int kMaxCluster = 32;
    explicit Periodic(uint64_t seed) : SegmentedNode(kParamCount), seed_(seed) {}

protected:
    bool on_prepare() override {
        rate_.configure(sample_rate(), 20.0);
        return true;
    }
    void on_reset() noexcept override {
        rng_.reseed(seed_);
        rate_.reset(param(kRate));
        countdown_ = 0.0;  // first hit at frame 0
        hit_index_ = 0;
        pulse_pos_ = pulse_len_ = 0;
        sub_count_ = sub_next_ = 0;
        sub_clock_ = 0;
    }
    void on_parameter(uint32_t index, double value) noexcept override {
        if (index == kRate) rate_.set_target(value);
    }
    void render(const NodeIO& io, uint32_t offset, uint32_t count) noexcept override {
        float* out = output_channel(io, 0, 0);
        if (out == nullptr) return;
        const double sr = sample_rate();
        for (uint32_t i = 0; i < count; ++i) {
            const double rate = rate_.next();
            if (countdown_ <= 0.0) start_hit(sr, rate);
            countdown_ -= 1.0;
            while (sub_next_ < sub_count_ && sub_at_[static_cast<size_t>(sub_next_)] <= sub_clock_) {
                start_pulse(sr, hit_energy_ * sub_amp_[static_cast<size_t>(sub_next_)]);
                ++sub_next_;
            }
            ++sub_clock_;
            double x = 0.0;
            if (pulse_pos_ < pulse_len_) {
                const double env = std::sin(kPi * (pulse_pos_ + 0.5) / pulse_len_);
                x = env * (pulse_amp_ + noise_amp_ * static_cast<double>(rng_.next_bipolar()));
                ++pulse_pos_;
            }
            out[offset + i] = static_cast<float>(x);
        }
    }

private:
    void start_hit(double sr, double rate) noexcept {
        const int every = std::max(1, static_cast<int>(param(kAccentEvery)));
        const bool accent = hit_index_ % static_cast<uint64_t>(every) == 0;
        hit_energy_ = param(kEnergy) * (accent ? 1.0 : 1.0 - param(kAccentGain));
        // Cluster: N micro-contacts over cluster_ms. shape > 0: rising (the
        // last is loudest, e.g. a clock's soft unlock before the drop),
        // shape < 0: falling (rattle dying away). Range 18 dB at |shape| = 1.
        sub_count_ = std::clamp(static_cast<int>(param(kCluster)), 1, kMaxCluster);
        sub_next_ = 0;
        sub_clock_ = 0;
        const double span = param(kClusterMs) * sr / 1000.0;
        const double shape = param(kClusterShape);
        for (int k = 0; k < sub_count_; ++k) {
            double p = sub_count_ > 1 ? static_cast<double>(k) / (sub_count_ - 1) : 0.0;
            if (k > 0 && k < sub_count_ - 1) {
                p += (rng_.next_unit() - 0.5) * 0.6 / (sub_count_ - 1);
            }
            const double level = shape >= 0.0 ? std::pow(8.0, shape * (p - 1.0)) : std::pow(8.0, shape * p);
            sub_at_[static_cast<size_t>(k)] = static_cast<uint64_t>(std::max(0.0, p * span));
            sub_amp_[static_cast<size_t>(k)] = level * (k == 0 || sub_count_ == 1 ? 1.0 : 0.6 + 0.4 * rng_.next_unit());
        }
        // Next interval: swing lengthens even steps and shortens odd ones.
        const double swing = param(kSwing) * (hit_index_ % 2 == 0 ? 1.0 : -1.0);
        const double jitter = 1.0 + 0.3 * param(kJitter) * (2.0 * rng_.next_unit() - 1.0);
        countdown_ += std::max(1.0, sr / rate * (1.0 + swing) * jitter);
        ++hit_index_;
    }
    void start_pulse(double sr, double energy) noexcept {
        pulse_len_ = std::max<uint32_t>(1, static_cast<uint32_t>(std::lround(param(kContactMs) * sr / 1000.0)));
        pulse_pos_ = 0;
        pulse_amp_ = energy * kPi / (2.0 * pulse_len_);
        noise_amp_ = energy * param(kNoiseMix) / std::sqrt(static_cast<double>(pulse_len_));
    }
    uint64_t seed_;
    Random rng_;
    LinearSmoother rate_;
    double countdown_ = 0.0;
    uint64_t hit_index_ = 0;
    uint32_t pulse_pos_ = 0, pulse_len_ = 0;
    double pulse_amp_ = 0.0, noise_amp_ = 0.0;
    double hit_energy_ = 0.0;
    std::array<uint64_t, kMaxCluster> sub_at_{};
    std::array<double, kMaxCluster> sub_amp_{};
    int sub_count_ = 0, sub_next_ = 0;
    uint64_t sub_clock_ = 0;
};

}  // namespace

NodeDescriptor make_friction_descriptor() {
    NodeDescriptor d;
    d.type = "sf.excitation.friction";
    d.node_version = 1;
    d.label = "Friction";
    d.category = "excitation";
    d.description = "Stick-slip clicks plus scrape noise; automate speed/pressure for gestures. Feed a resonator or filter.";
    d.ports = {audio_out("audio_out", 1, "Friction excitation (mono)")};
    d.parameters = {
        float_param("speed", "Speed", "normalized", 0.5, 0.0, 1.0, "linear", 15.0, UpdateRate::Sample,
                    "Sliding speed; 0 = no contact. Slip rate 5 Hz .. 2 kHz."),
        float_param("pressure", "Pressure", "normalized", 0.6, 0.0, 1.0, "linear", 15.0, UpdateRate::Sample),
        float_param("roughness", "Roughness", "normalized", 0.5, 0.0, 1.0, "linear", 0.0, UpdateRate::Block,
                    "Timing irregularity of the stick-slip events."),
        float_param("grain", "Graininess", "normalized", 0.5, 0.0, 1.0, "linear", 0.0, UpdateRate::Block,
                    "1 = discrete stick-slip clicks, 0 = smooth scrape noise."),
        float_param("brightness", "Brightness", "normalized", 0.6, 0.0, 1.0, "linear", 0.0, UpdateRate::Block),
    };
    d.factory = [](const NodeCreateContext& ctx) { return std::make_unique<Friction>(ctx.node_seed); };
    return d;
}

NodeDescriptor make_wind_descriptor() {
    NodeDescriptor d;
    d.type = "sf.source.wind";
    d.node_version = 1;
    d.label = "Wind";
    d.category = "source";
    d.description = "Gusting broadband noise with a resonant whistle band.";
    d.ports = {audio_out("audio_out", 1)};
    d.parameters = {
        float_param("intensity", "Intensity", "normalized", 0.6, 0.0, 1.0, "linear", 30.0, UpdateRate::Sample),
        float_param("gustiness", "Gustiness", "normalized", 0.5, 0.0, 1.0, "linear", 0.0, UpdateRate::Block,
                    "Depth of the slow gust modulation."),
        float_param("gust_rate_hz", "Gust rate", "Hz", 0.3, 0.02, 3.0, "log", 0.0, UpdateRate::Block),
        float_param("pitch_hz", "Whistle pitch", "Hz", 600.0, 80.0, 6000.0, "log", 0.0, UpdateRate::Block),
        float_param("whistle", "Whistle", "normalized", 0.3, 0.0, 1.0, "linear", 0.0, UpdateRate::Block,
                    "Mix of the resonant whistle band (higher = narrower and louder)."),
        float_param("brightness", "Brightness", "normalized", 0.5, 0.0, 1.0, "linear", 0.0, UpdateRate::Block),
        enum_param("spectrum", "Spectrum model", {"legacy", "turbulence"}, 0, false,
                   "turbulence: power-law spectrum (relaxation noise) with a gust-driven corner, as recorded wind sounds."),
        float_param("slope_db_oct", "Spectral slope", "dB/oct", -5.0, -5.9, 0.0, "linear", 0.0, UpdateRate::Block,
                    "turbulence: slope between the corners (Kolmogorov-like turbulence ~ -5 dB/oct)."),
        float_param("corner_hz", "Corner frequency", "Hz", 800.0, 50.0, 12000.0, "log", 0.0, UpdateRate::Block,
                    "turbulence: above this the spectrum falls a further 12 dB/oct; follows the gusts."),
        float_param("turbulence_db", "Turbulence", "dB", 1.5, 0.0, 12.0, "linear", 0.0, UpdateRate::Block,
                    "Std of the level flutter inside a gust (2-12 Hz eddies); 0 = smooth gusts."),
    };
    d.factory = [](const NodeCreateContext& ctx) { return std::make_unique<Wind>(ctx.node_seed); };
    return d;
}

NodeDescriptor make_crackle_descriptor() {
    NodeDescriptor d;
    d.type = "sf.source.crackle";
    d.node_version = 1;
    d.label = "Crackle";
    d.category = "source";
    d.description = "Random crackles and pops (fire, embers, static); mostly small with occasional big pops.";
    d.ports = {audio_out("audio_out", 1)};
    d.parameters = {
        float_param("density_hz", "Density", "Hz", 8.0, 0.5, 200.0, "log", 0.0, UpdateRate::Block,
                    "Average crackles per second."),
        float_param("intensity", "Intensity", "normalized", 0.6, 0.0, 1.0, "linear", 0.0, UpdateRate::Block),
        float_param("size_ms", "Grain size", "ms", 3.0, 0.3, 30.0, "log", 0.0, UpdateRate::Block,
                    "Decay time of each crackle."),
        float_param("brightness", "Brightness", "normalized", 0.6, 0.0, 1.0, "linear", 0.0, UpdateRate::Block),
        float_param("burst_db", "Clustering", "dB", 5.0, 0.0, 12.0, "linear", 0.0, UpdateRate::Block,
                    "Std of the crackle rate (10 log10): bursts and lulls; 0 = an even random patter."),
    };
    d.factory = [](const NodeCreateContext& ctx) { return std::make_unique<Crackle>(ctx.node_seed); };
    return d;
}

NodeDescriptor make_periodic_descriptor() {
    NodeDescriptor d;
    d.type = "sf.excitation.periodic";
    d.node_version = 1;
    d.label = "Periodic Exciter";
    d.category = "excitation";
    d.description = "Clocked contact pulses with jitter, accents and swing; feed a resonator for gears, clocks, machines.";
    d.ports = {audio_out("audio_out", 1)};
    d.parameters = {
        float_param("rate_hz", "Rate", "Hz", 4.0, 0.25, 200.0, "log", 20.0, UpdateRate::Sample,
                    "Hits per second (automate for spin-up / slow-down)."),
        float_param("jitter", "Jitter", "normalized", 0.1, 0.0, 1.0, "linear", 0.0, UpdateRate::Block,
                    "Random timing deviation (up to ±30%)."),
        int_param("accent_every", "Accent every", "count", 4, 1, 16, false, "Every N-th hit is accented."),
        float_param("accent_gain", "Accent difference", "normalized", 0.5, 0.0, 1.0, "linear", 0.0, UpdateRate::Block,
                    "How much quieter the non-accented hits are."),
        float_param("swing", "Swing", "ratio", 0.0, 0.0, 0.5, "linear", 0.0, UpdateRate::Block),
        float_param("energy", "Energy", "normalized", 0.7, 0.0, 1.0, "linear", 0.0, UpdateRate::Block),
        float_param("contact_ms", "Contact time", "ms", 1.0, 0.1, 20.0, "log", 0.0, UpdateRate::Block),
        float_param("noise_mix", "Contact noise", "normalized", 0.2, 0.0, 1.0, "linear", 0.0, UpdateRate::Block),
        int_param("cluster", "Hits per cluster", "count", 1, 1, Periodic::kMaxCluster, false,
                  "Micro-contacts per hit (escapement unlock + drop, gear-train rattle)."),
        float_param("cluster_ms", "Cluster duration", "ms", 20.0, 1.0, 300.0, "log", 0.0, UpdateRate::Block,
                    "Time span of one cluster."),
        float_param("cluster_shape", "Cluster shape", "normalized", 0.0, -1.0, 1.0, "linear", 0.0, UpdateRate::Block,
                    "> 0: rising (last contact loudest), < 0: falling; 18 dB range at ±1."),
    };
    d.factory = [](const NodeCreateContext& ctx) { return std::make_unique<Periodic>(ctx.node_seed); };
    return d;
}

}  // namespace sonoforge::dsp
