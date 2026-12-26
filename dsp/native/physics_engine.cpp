// sf.physics.engine — engines and motors.
//
//   combustion  a four-stroke engine: each cylinder fires once every two
//               turns, so pulses arrive at f = rpm / 60 * cylinders / 2. Each
//               exhaust blow-down is a short pressure pulse (stronger and
//               brighter under load, with cycle-to-cycle variation and
//               occasional misfires) that excites the exhaust pipe, a tube of
//               length L with hot gas (c ~ 500 m/s): resonances at
//               (2n - 1) c / 4L, then a muffler low-pass. Intake roar (noise
//               modulated by the firing) and valvetrain ticking at the cam
//               frequency complete it (cf. Farnell, Designing Sound ch. 40-41;
//               Baldan et al. DAFx 2015 engine models).
//   electric    an electric motor: magnetic whine at the pole-passing
//               frequency rpm / 60 * poles and harmonics, the inverter's PWM
//               carrier, bearing noise and the cooling fan's blade passing.
// rpm and load are sample-rate automatable (rev-ups, gear changes).
// `hunting_pct` is the standard deviation of the rpm wander, `unsteady_db` that
// of the level; `asymmetry` is the fixed difference between poles (rotor
// eccentricity), which adds sidebands at the shaft rate. The inverter carrier
// is crystal-controlled, so its frequency does not wander.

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

constexpr int kPipeModes = 6;
constexpr double kFanBlades = 7.0;   // cooling fan on the motor shaft
enum Kind : int { kCombustion, kElectric };
enum P : uint32_t { kKind, kRpm, kLoad, kCylinders, kIrregular, kMisfire, kPipeLength, kGasSpeed, kMufflerHz, kIntakeDb,
                    kMechDb, kPoles, kPwmHz, kWhineDb, kGainDb, kPipeQ, kHunting, kUnsteadyDb, kAsymmetry, kParamCount };

class Engine final : public SegmentedNode {
public:
    explicit Engine(uint64_t seed) : SegmentedNode(kParamCount), seed_(seed) {}

protected:
    bool on_prepare() override {
        rpm_.configure(sample_rate(), 40.0);
        load_.configure(sample_rate(), 40.0);
        return true;
    }
    void on_reset() noexcept override {
        rng_.reseed(derive_seed(seed_, 0x656e67ull));
        for (auto& m : pipe_) m.ic1 = m.ic2 = 0.0;
        intake_.ic1 = intake_.ic2 = 0.0;
        bearing_.ic1 = bearing_.ic2 = 0.0;
        fire_phase_ = cam_phase_ = rot_phase_ = shaft_ = pwm_phase_ = 0.0;
        fire_index_ = 0;
        cyl_ = 0;
        pulse_ = tick_ = 0.0;
        muff_ = 0.0;
        clock_ = 0;
        interval_ = 1.0;
        hunt_.configure(0.7, sample_rate());
        hunt_.reset(derive_seed(seed_, 0x68756e74ull));
        level_.configure(1.5, sample_rate());
        level_.reset(derive_seed(seed_, 0x6c65766cull));
        pole_level_.reset(derive_seed(seed_, 0x706f6c31ull));
        pole_time_.reset(derive_seed(seed_, 0x706f6c32ull));
        rpm_.reset(param(kRpm));
        load_.reset(param(kLoad));
        tune();
    }
    void on_parameter(uint32_t i, double v) noexcept override {
        if (i == kRpm) rpm_.set_target(v);
        else if (i == kLoad) load_.set_target(v);
        else tune();
    }

    void render(const NodeIO& io, uint32_t offset, uint32_t count) noexcept override {
        float* out = output_channel(io, 0, 0);
        if (out == nullptr) return;
        const double sr = sample_rate();
        const int kind = static_cast<int>(param(kKind));
        const double gain = std::pow(10.0, param(kGainDb) / 20.0);
        const double intake_g = param(kIntakeDb) <= -79.0 ? 0.0 : std::pow(10.0, param(kIntakeDb) / 20.0);
        const double mech_g = param(kMechDb) <= -79.0 ? 0.0 : std::pow(10.0, param(kMechDb) / 20.0);
        const double whine_g = std::pow(10.0, param(kWhineDb) / 20.0);
        const double muff_a = 1.0 - std::exp(-kTwoPi * param(kMufflerHz) / sr);
        const double ng = white_noise_gain(sr);
        const double unsteady = param(kUnsteadyDb);
        const double asym = param(kAsymmetry);
        const int cyl = std::max(1, static_cast<int>(param(kCylinders)));
        for (uint32_t i = 0; i < count; ++i) {
            const double rpm = std::max(0.0, rpm_.next());
            const double load = std::clamp(load_.next(), 0.0, 1.0);
            const double w = ng * static_cast<double>(rng_.next_bipolar());   // only used through filters
            // Idle / cruise hunting: the governor (or a foot, or the mains
            // load) never holds rpm exactly - it wanders at ~0.7 Hz.
            const double turn = std::max(0.0, 1.0 + param(kHunting) * 0.01 * hunt_.next());
            const double surge = level_.next();
            double y = 0.0;
            if (kind == kCombustion) {
                const double f_fire = rpm * turn / 60.0 * cyl / 2.0;
                fire_phase_ += f_fire / interval_ / sr;
                if (fire_phase_ >= 1.0) {   // next cylinder fires
                    fire_phase_ -= std::floor(fire_phase_);
                    cyl_ = (cyl_ + 1) % cyl;
                    Random r(derive_seed(seed_, 0x66697265ull + fire_index_++));
                    const bool misfire = r.next_unit() < param(kMisfire);
                    // Per-cylinder character (fixed) and cycle-to-cycle variation.
                    Random c(derive_seed(seed_, 0x63796cull + static_cast<uint64_t>(cyl_)));
                    const double cyl_gain = 0.85 + 0.3 * c.next_unit();
                    const double var = 1.0 + param(kIrregular) * 0.4 * (r.next_unit() - 0.5);
                    // Cycle-to-cycle combustion variability: the next firing
                    // interval varies by a few % (crank-speed fluctuation),
                    // held for the whole interval - the lope of a real engine.
                    interval_ = 1.0 + param(kIrregular) * 0.06 * (r.next_unit() + r.next_unit() - 1.0);
                    pulse_ += misfire ? 0.0 : (0.3 + 0.7 * load) * cyl_gain * var;
                    tick_ += 1.0;
                }
                // Blow-down pulse: decays in ~1.5 ms (shorter = brighter under load).
                const double tau = (2.0 - 1.2 * load) * 1e-3;
                const double x = pulse_ * (1.0 + 0.3 * w);
                pulse_ *= std::exp(-1.0 / (tau * sr));
                double pipe = 0.0;
                for (auto& m : pipe_) pipe += m.band(x);
                muff_ += muff_a * (pipe + 0.3 * x - muff_);
                y = muff_;
                if (intake_g > 0.0) y += intake_g * (0.2 + load) * (0.5 + pulse_) * intake_.band(w) * 0.2;
                if (mech_g > 0.0) {   // valvetrain ticks (cam = half crank speed)
                    cam_phase_ += rpm * turn / 120.0 / sr;
                    if (cam_phase_ >= 1.0) {
                        cam_phase_ -= 1.0;
                        tick_ += 0.5;
                    }
                    y += mech_g * tick_ * bearing_.band(w) * 0.5;
                    tick_ *= std::exp(-1.0 / (0.0004 * sr));
                }
            } else {
                // Electric motor: pole-passing whine + PWM carrier + bearings + fan.
                const double f_rot = rpm * turn / 60.0;
                shaft_ += f_rot / sr;
                shaft_ -= std::floor(shaft_);
                rot_phase_ += f_rot * param(kPoles) / sr;
                rot_phase_ -= std::floor(rot_phase_);
                // Unequal poles: 30 % rms force and 8 % of a pole pitch at 1.
                const double ph = asym > 0.0 ? rot_phase_ + asym * 0.08 * pole_time_.at(shaft_) : rot_phase_;
                double whine = 0.0;
                for (int k = 1; k <= 5; ++k) {
                    if (f_rot * param(kPoles) * k < 0.45 * sr) whine += std::sin(kTwoPi * k * ph) / (k * k);
                }
                if (asym > 0.0) whine *= 1.0 + asym * 0.3 * pole_level_.at(shaft_);
                pwm_phase_ += param(kPwmHz) / sr;
                pwm_phase_ -= std::floor(pwm_phase_);
                const double pwm = param(kPwmHz) < 0.45 * sr ? std::sin(kTwoPi * pwm_phase_) * 0.15 * load : 0.0;
                const double speed = std::min(1.5, rpm / 6000.0);
                y = whine_g * (0.2 + load) * speed * whine + whine_g * pwm;
                if (mech_g > 0.0) y += mech_g * speed * bearing_.band(w) * 0.3;
                if (intake_g > 0.0) y += intake_g * speed * speed * (0.6 + 0.4 * std::cos(kTwoPi * kFanBlades * shaft_)) * intake_.band(w) * 0.3;
            }
            if (unsteady > 0.0) y *= lognormal_gain(unsteady, surge);
            out[offset + i] = static_cast<float>(soft_ceiling(y * gain));
            ++clock_;
        }
        for (auto& m : pipe_) m.flush();
        intake_.flush();
        bearing_.flush();
        if (std::fabs(muff_) < 1e-25) muff_ = 0.0;
    }

private:
    void tune() noexcept {
        const double sr = sample_rate();
        const double L = param(kPipeLength), c = param(kGasSpeed);
        for (int n = 0; n < kPipeModes; ++n) {
            const double f = (2.0 * n + 1.0) * c / (4.0 * L);   // closed (engine) - open (tailpipe) tube
            pipe_[static_cast<size_t>(n)].set(std::min(f, 0.45 * sr), param(kPipeQ), sr);
        }
        intake_.set(900.0, 0.7, sr);
        bearing_.set(5000.0, 1.2, sr);
    }

    uint64_t seed_;
    Random rng_;
    std::array<Svf, kPipeModes> pipe_{};
    double interval_ = 1.0;
    SlowNoise hunt_;
    Unsteadiness level_;
    RevolutionProfile pole_level_, pole_time_;
    Svf intake_, bearing_;
    LinearSmoother rpm_, load_;
    double fire_phase_ = 0, cam_phase_ = 0, rot_phase_ = 0, shaft_ = 0, pwm_phase_ = 0, pulse_ = 0, tick_ = 0, muff_ = 0;
    int cyl_ = 0;
    uint64_t fire_index_ = 0;
    uint64_t clock_ = 0;
};

}  // namespace

NodeDescriptor make_physics_engine_descriptor() {
    NodeDescriptor d;
    d.type = "sf.physics.engine";
    d.node_version = 1;
    d.label = "Engine / Motor";
    d.category = "physics";
    d.description = "Four-stroke combustion engine (firing pulses -> exhaust pipe resonances -> muffler) or electric "
                    "motor (pole whine, PWM, bearings, fan). Automate rpm / load.";
    d.ports = {audio_out("audio_out", 1)};
    auto f = [](const char* id, const char* label, const char* unit, double def, double lo, double hi,
                const char* map = "linear", const char* desc = "") {
        return float_param(id, label, unit, def, lo, hi, map, 0.0, UpdateRate::Block, desc);
    };
    d.parameters = {
        enum_param("kind", "Type", {"combustion", "electric"}, 0, false),
        float_param("rpm", "Speed (rpm)", "rpm", 900.0, 0.0, 20000.0, "linear", 40.0, UpdateRate::Sample),
        float_param("load", "Mechanical load", "normalized", 0.3, 0.0, 1.0, "linear", 40.0, UpdateRate::Sample,
                    "Throttle / torque: stronger, brighter pulses."),
        f("cylinders", "Cylinders", "count", 4.0, 1.0, 12.0),
        f("irregularity", "Unevenness", "normalized", 0.3, 0.0, 1.0),
        f("misfire", "Misfires", "ratio", 0.0, 0.0, 0.5),
        f("pipe_length_m", "Exhaust length", "m", 1.8, 0.2, 6.0, "log"),
        f("gas_speed", "Exhaust sound speed", "m/s", 500.0, 340.0, 700.0, "linear", "Speed of sound in the hot exhaust."),
        f("muffler_hz", "Muffler cutoff", "Hz", 1200.0, 80.0, 16000.0, "log"),
        f("intake_db", "Intake noise", "dB", -18.0, -80.0, 12.0),
        f("mech_db", "Mechanical noise", "dB", -24.0, -80.0, 12.0, "linear", "Valvetrain ticks / bearings."),
        f("poles", "Poles", "count", 4.0, 1.0, 48.0, "linear", "electric: magnetic poles passing per turn."),
        f("pwm_hz", "PWM carrier", "Hz", 8000.0, 500.0, 20000.0, "log"),
        f("whine_db", "Magnetic whine", "dB", 0.0, -60.0, 24.0),
        f("gain_db", "Gain", "dB", 0.0, -60.0, 40.0),
        f("pipe_q", "Exhaust Q", "Q", 6.0, 0.7, 20.0, "log", "Resonance sharpness of the exhaust tube (lower = damped by flow / muffler)."),
        f("hunting_pct", "Speed wander", "%", 0.8, 0.0, 8.0, "linear", "Std of the slow random rpm wander (idle hunting, an unsteady foot, load changes)."),
        f("unsteady_db", "Level fluctuation", "dB", 0.6, 0.0, 12.0, "linear", "Std of the level; 0 = steady."),
        f("asymmetry", "Pole differences", "normalized", 0.3, 0.0, 1.0, "linear", "electric: fixed differences between poles / eccentric rotor (0 = identical)."),
    };
    d.factory = [](const NodeCreateContext& ctx) { return std::make_unique<Engine>(ctx.node_seed); };
    return d;
}

}  // namespace sonoforge::dsp
