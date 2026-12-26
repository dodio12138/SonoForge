// sf.physics.aero — aeroacoustic sounds (air moving past or through objects).
//
//   swing   a stick / sword / whip swept through the air (trigger): the speed
//           follows v = v_peak sin^2(pi x^g), x = t / T, with g chosen so that
//           the peak falls at `swing_peak` (an arm accelerates longer than it
//           brakes); peak speed, duration and shape differ from swing to swing.
//           The object is a rotating cylinder of diameter d and length L,
//           split into 8 segments at radius x_i L; each sheds vortices at the
//           Aeolian frequency f_i = St v x_i / d (Strouhal St ~ 0.2), narrow
//           while the flow is laminar and broad once the Reynolds number
//           Re = v d / nu exceeds ~1e3. Compact dipole (Curle): p ~ F' / c with
//           lift F ~ rho v^2 d L and rate f ~ v / d, so p ~ v^3, independent of
//           d for a coherent wake; a real wake is coherent over l_c ~ 3 d only
//           and the L / l_c patches add in power: p ~ v^3 sqrt(L d). The dipole
//           sweeps past the listener, so the level follows |sin| of the swing
//           angle (Selfridge, Reiss et al., JAES 2017-18).
//   flow    a steady jet (hiss, steam, air hose): Lighthill's law gives
//           acoustic power ~ D^2 U^8, so pressure ~ D U^4; the spectrum peaks
//           near 0.2 U / D for a nozzle of diameter D.
//   cavity  blowing across a bottle: Helmholtz resonance
//           f_H = c / (2 pi) sqrt(A / (V L_eff)), L_eff = neck + 1.7 r;
//           below `onset_speed` the jet only excites it as filtered noise,
//           above it the edge tone locks in and the tone grows.
//   fan     a rotor of B blades at rpm: tones at the blade-passing frequency
//           B rpm / 60 and harmonics (p ~ tip speed^2.5), plus broadband noise
//           (p ~ tip speed^3) modulated by it. Blades are never identical:
//           `asymmetry` adds the fixed once-per-turn pattern (sidebands at
//           the shaft rate).
// The laws above are for the total rms pressure. The noise bands are therefore
// normalised to a fixed rms: their bandwidth grows with speed, which would
// otherwise add another sqrt(v) (it did: v^4.0 and U^4.4 were measured).
//
// Nothing blown or driven is perfectly steady: `unsteady_db` is the standard
// deviation of the level (surge at `unsteady_hz` + ripple 6x faster) and
// `wander_pct` that of the tone frequency / rotor speed (3x slower: inertia).
// `speed` (and `rpm`) are sample-rate automatable. Block-size independent.

#include <algorithm>
#include <array>
#include <cmath>

#include "native_nodes.hpp"
#include "node_base.hpp"
#include "physics_core.hpp"
#include "slow_noise.hpp"
#include "sonoforge/random.hpp"

namespace sonoforge::dsp {
namespace {

using physics::Svf;

constexpr int kSegments = 8;
constexpr double kNu = 1.5e-5;   // kinematic viscosity of air (m^2/s)
constexpr double kC = 343.0;

enum Pattern : int { kSwing, kFlow, kCavity, kFan };
enum P : uint32_t { kPattern, kSpeed, kSwingMs, kDiameter, kLength, kStrouhal, kToneDb, kWakeDb, kVolume, kNeckRadius,
                    kNeckLength, kOnset, kRpm, kBlades, kGainDb, kUnsteadyDb, kUnsteadyHz, kWanderPct, kAsymmetry,
                    kSwingPeak, kSwingVariation, kParamCount };

class Aero final : public SegmentedNode {
public:
    explicit Aero(uint64_t seed) : SegmentedNode(kParamCount), seed_(seed) {}

protected:
    bool on_prepare() override {
        speed_.configure(sample_rate(), 15.0);
        rpm_.configure(sample_rate(), 50.0);
        return true;
    }
    void on_reset() noexcept override {
        noise_.reseed(derive_seed(seed_, 0x6165726full));
        for (auto& s : seg_) s.ic1 = s.ic2 = 0.0;
        wake_.ic1 = wake_.ic2 = 0.0;
        cav_.ic1 = cav_.ic2 = 0.0;
        swing_pos_ = -1.0;
        phase_ = shaft_ = 0.0;
        swing_T_ = 1.0;
        swing_g_ = 1.0;
        configure_unsteadiness();
        level_.reset(derive_seed(seed_, 0x6c65766cull));
        wander_.reset(derive_seed(seed_, 0x77616e64ull));
        blade_level_.reset(derive_seed(seed_, 0x626c6431ull));
        blade_time_.reset(derive_seed(seed_, 0x626c6432ull));
        seg_gain_.fill(0.0);
        wake_gain_ = 0.0;
        tone_amp_ = 0.0;
        clock_ = 0;
        retune_ = true;
        speed_.reset(param(kSpeed));
        rpm_.reset(param(kRpm));
    }
    void on_parameter(uint32_t i, double v) noexcept override {
        if (i == kSpeed) speed_.set_target(v);
        else if (i == kRpm) rpm_.set_target(v);
        // The filters of another pattern must not sound with old coefficients
        // until the next point of the retuning grid.
        if (i == kPattern) retune_ = true;
    }
    void on_trigger(uint32_t, uint64_t event_id) noexcept override {
        Random r(derive_seed(seed_, event_id));
        swing_pos_ = 0.0;
        // Swing-to-swing spread of a trained arm: peak speed 6 % (level
        // 60 log10 v -> 1.5 dB), duration 8 %, position of the peak 0.04.
        const double var = param(kSwingVariation);
        auto g = [&] { return std::clamp(next_gaussian(r), -2.5, 2.5); };
        swing_vel_ = param(kSpeed) * std::exp(0.06 * var * g());
        swing_T_ = param(kSwingMs) / 1000.0 * std::exp(0.08 * var * g());
        const double peak = std::clamp(param(kSwingPeak) + 0.04 * var * g(), 0.15, 0.9);
        swing_g_ = std::log(0.5) / std::log(peak);   // peak^g = 1/2
    }

    void render(const NodeIO& io, uint32_t offset, uint32_t count) noexcept override {
        float* out = output_channel(io, 0, 0);
        if (out == nullptr) return;
        const double sr = sample_rate();
        const int pattern = static_cast<int>(param(kPattern));
        const double tone_g = std::pow(10.0, param(kToneDb) / 20.0);
        const double wake_g = param(kWakeDb) <= -79.0 ? 0.0 : std::pow(10.0, param(kWakeDb) / 20.0);
        const double gain = std::pow(10.0, param(kGainDb) / 20.0);
        const double d = param(kDiameter) / 1000.0;
        const double st = param(kStrouhal);
        const double ng = white_noise_gain(sr);
        const double unsteady = param(kUnsteadyDb);
        const double wander = param(kWanderPct) / 100.0;
        const double asym = param(kAsymmetry);
        // Incoherent wake patches: sqrt(L d), 1 for 0.8 m x 12 mm.
        const double wake_size = std::sqrt(param(kLength) / 0.8 * d / 0.012);
        configure_unsteadiness();
        for (uint32_t i = 0; i < count; ++i) {
            const double vs = std::max(0.0, speed_.next());
            const double rpm = std::max(0.0, rpm_.next());
            const double w = static_cast<double>(noise_.next_bipolar());
            const double surge = level_.next();
            const double fm = 1.0 + wander * wander_.next();
            double y = 0.0;
            if (pattern == kSwing) {
                double v = 0.0, dir = 0.0;
                if (swing_pos_ >= 0.0) {
                    const double x = std::pow(swing_pos_ / swing_T_, swing_g_);
                    dir = std::fabs(std::sin(kPi * x));   // dipole sweeping past the listener
                    v = swing_vel_ * dir * dir;
                    swing_pos_ += 1.0 / sr;
                    if (swing_pos_ >= swing_T_) swing_pos_ = -1.0;
                }
                if (retune_ || (clock_ & 15u) == 0) retune_swing(v, d, st, sr);
                const double vn = v / 30.0;   // level reference: 30 m/s
                for (int k = 0; k < kSegments; ++k) {
                    const double xk = (k + 0.5) / kSegments;
                    const double a = std::pow(vn * xk, 3.0) / kSegments;
                    y += tone_g * a * kSwingTone * seg_gain_[static_cast<size_t>(k)] * seg_[static_cast<size_t>(k)].band(w);
                }
                y += wake_g * std::pow(vn, 3.0) * kSwingWake * wake_gain_ * wake_.band(w);
                y *= dir * wake_size;
            } else if (pattern == kFlow) {
                if (retune_ || (clock_ & 15u) == 0) set_wake(std::clamp(st * std::max(vs, 0.1) / d, 40.0, 0.4 * sr), 0.6, sr);
                const double vn = vs / 30.0;
                y = (tone_g + wake_g) * vn * vn * vn * vn * (d / 0.012) * kJet * wake_gain_ * wake_.band(w);
            } else if (pattern == kCavity) {
                // Helmholtz resonator: f = c/(2 pi) sqrt(A / (V L_eff)).
                const double r = param(kNeckRadius) / 1000.0;
                const double A = kPi * r * r;
                const double V = param(kVolume) * 1e-6;
                const double Leff = param(kNeckLength) / 1000.0 + 1.7 * r;
                const double fh = kC / kTwoPi * std::sqrt(A / (V * Leff));
                if (retune_ || (clock_ & 63u) == 0) cav_.set(std::min(fh, 0.4 * sr), 40.0, sr);
                const double over = std::max(0.0, vs - param(kOnset));
                const double target = std::min(1.0, over / std::max(0.1, param(kOnset)));
                tone_amp_ += (target - tone_amp_) * (1.0 - std::exp(-1.0 / (0.03 * sr)));
                phase_ += std::min(fh * fm, 0.45 * sr) / sr;
                phase_ -= std::floor(phase_);
                const double vn = vs / 10.0;
                const double breath = wake_g * vn * vn * ng * w * 0.2;
                y = tone_g * (cav_.band(ng * w) * vn * vn * 2.0 + 0.5 * tone_amp_ * std::sin(kTwoPi * phase_)) + breath;
            } else {   // fan
                const double bpf = param(kBlades) * rpm / 60.0 * fm;
                phase_ += bpf / sr;
                phase_ -= std::floor(phase_);
                shaft_ += rpm / 60.0 * fm / sr;
                shaft_ -= std::floor(shaft_);
                // Unequal blades: at asymmetry 1 their load differs by 30 % rms
                // and their spacing by 8 % of the pitch.
                const double load = asym > 0.0 ? 1.0 + asym * 0.3 * blade_level_.at(shaft_) : 1.0;
                const double ph = asym > 0.0 ? phase_ + asym * 0.08 * blade_time_.at(shaft_) : phase_;
                const double tip = rpm / 60.0 * kPi * param(kLength);   // tip speed (m/s), length = rotor diameter
                const double vn = tip / 30.0;
                double h = 0.0;
                for (int k = 1; k <= 6; ++k) {
                    if (bpf * k < 0.45 * sr) h += std::sin(kTwoPi * k * ph) / k;
                }
                if (retune_ || (clock_ & 63u) == 0) set_wake(std::clamp(st * std::max(tip, 0.1) / std::max(d, 1e-3), 80.0, 0.4 * sr), 0.5, sr);
                const double mod = load * (0.6 + 0.4 * std::cos(kTwoPi * ph));
                y = tone_g * std::pow(vn, 2.5) * load * h * 0.3 + wake_g * std::pow(vn, 3.0) * mod * kFanNoise * wake_gain_ * wake_.band(w);
            }
            if (unsteady > 0.0) y *= lognormal_gain(unsteady, surge);
            out[offset + i] = static_cast<float>(soft_ceiling(y * gain));
            retune_ = false;
            ++clock_;
        }
        for (auto& s : seg_) s.flush();
        wake_.flush();
        cav_.flush();
    }

private:
    void retune_swing(double v, double d, double st, double sr) noexcept {
        for (int k = 0; k < kSegments; ++k) {
            const double vk = std::max(0.05, v * (k + 0.5) / kSegments);
            const double f = std::clamp(st * vk / d, 30.0, 0.4 * sr);
            const double re = vk * d / kNu;
            // Laminar shedding is nearly tonal; turbulent wakes broaden it.
            const double q = std::clamp(30.0 / (1.0 + re / 1000.0), 1.5, 30.0);
            seg_[static_cast<size_t>(k)].set(f, q, sr);
            seg_gain_[static_cast<size_t>(k)] = unit_band_gain(seg_[static_cast<size_t>(k)]);
        }
        set_wake(std::clamp(0.5 * st * std::max(v, 0.1) / d, 60.0, 0.4 * sr), 0.5, sr);
    }
    void set_wake(double f, double q, double sr) noexcept {
        wake_.set(f, q, sr);
        wake_gain_ = unit_band_gain(wake_);
    }
    void configure_unsteadiness() noexcept {
        level_.configure(param(kUnsteadyHz), sample_rate());
        wander_.configure(param(kUnsteadyHz) / 3.0, sample_rate());
    }

    // Rms of each noise part at the reference speed of 30 m/s and unit gain
    // (levels of the unnormalised bands at St = 0.2: swing and jet 12 mm,
    // fan 40 mm).
    static constexpr double kSwingTone = 0.253, kSwingWake = 0.0514, kJet = 0.131, kFanNoise = 0.080;

    uint64_t seed_;
    Random noise_;
    std::array<Svf, kSegments> seg_{};
    Svf wake_, cav_;
    std::array<double, kSegments> seg_gain_{};
    double wake_gain_ = 0.0, shaft_ = 0.0, swing_T_ = 1.0, swing_g_ = 1.0;
    Unsteadiness level_;
    SlowNoise wander_;
    RevolutionProfile blade_level_, blade_time_;
    LinearSmoother speed_, rpm_;
    double swing_pos_ = -1.0, swing_vel_ = 0.0, phase_ = 0.0, tone_amp_ = 0.0;
    uint64_t clock_ = 0;
    bool retune_ = true;   // recompute filter coefficients at the next sample
};

}  // namespace

NodeDescriptor make_physics_aero_descriptor() {
    NodeDescriptor d;
    d.type = "sf.physics.aero";
    d.node_version = 1;
    d.label = "Aeroacoustics";
    d.category = "physics";
    d.description = "Air flow sounds: swinging objects (Aeolian tones), jets (Lighthill U^8), cavity / bottle tones "
                    "(Helmholtz), fans (blade passing).";
    d.ports = {event_in("trigger"), audio_out("audio_out", 1)};
    auto f = [](const char* id, const char* label, const char* unit, double def, double lo, double hi,
                const char* map = "linear", const char* desc = "") {
        return float_param(id, label, unit, def, lo, hi, map, 0.0, UpdateRate::Block, desc);
    };
    d.parameters = {
        enum_param("pattern", "Pattern", {"swing", "flow", "cavity", "fan"}, 0, false),
        float_param("speed", "Speed", "m/s", 25.0, 0.0, 200.0, "linear", 15.0, UpdateRate::Sample,
                    "swing: peak tip speed; flow / cavity: jet speed."),
        f("swing_ms", "Swing duration", "ms", 350.0, 30.0, 3000.0, "log"),
        f("diameter_mm", "Diameter", "mm", 12.0, 0.5, 200.0, "log", "Object (swing), nozzle (flow) or blade (fan) diameter."),
        f("length_m", "Length", "m", 0.8, 0.05, 5.0, "log", "swing: object length; fan: rotor diameter."),
        f("strouhal", "Strouhal number", "ratio", 0.2, 0.05, 0.5),
        f("tone_db", "Tone level", "dB", 0.0, -60.0, 24.0),
        f("wake_db", "Wake level", "dB", -12.0, -80.0, 24.0, "linear", "-80 = off"),
        f("volume_ml", "Cavity volume", "ml", 500.0, 1.0, 50000.0, "log", "cavity: e.g. a 0.5 l bottle."),
        f("neck_radius_mm", "Neck radius", "mm", 9.0, 1.0, 100.0, "log"),
        f("neck_length_mm", "Neck length", "mm", 30.0, 1.0, 300.0, "log"),
        f("onset_speed", "Onset speed", "m/s", 8.0, 0.5, 50.0, "log", "cavity: jet speed at which the edge tone locks in."),
        float_param("rpm", "Speed (rpm)", "rpm", 1200.0, 0.0, 30000.0, "linear", 50.0, UpdateRate::Sample, "fan: rotor speed."),
        f("blades", "Blades", "count", 5.0, 1.0, 24.0),
        f("gain_db", "Gain", "dB", 0.0, -60.0, 40.0),
        f("unsteady_db", "Flow unsteadiness", "dB", 0.8, 0.0, 12.0, "linear", "Std of the level (flow surges, turbulence); 0 = perfectly steady."),
        f("unsteady_hz", "Fluctuation rate", "Hz", 1.5, 0.05, 20.0, "log"),
        f("wander_pct", "Pitch wander", "%", 0.4, 0.0, 5.0, "linear", "cavity / fan: std of the tone frequency / rotor speed; 0 = strictly periodic."),
        f("asymmetry", "Blade differences", "normalized", 0.3, 0.0, 1.0, "linear", "fan: fixed differences between blades (0 = identical)."),
        f("swing_peak", "Point of top speed", "ratio", 0.6, 0.2, 0.85, "linear", "swing: where in the swing the speed peaks (0.5 = symmetric)."),
        f("swing_variation", "Swing variation", "ratio", 1.0, 0.0, 3.0, "linear", "swing: swing-to-swing spread of speed, duration and shape (0 = none)."),
    };
    d.factory = [](const NodeCreateContext& ctx) { return std::make_unique<Aero>(ctx.node_seed); };
    return d;
}

}  // namespace sonoforge::dsp
