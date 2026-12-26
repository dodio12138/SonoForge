// sf.physics.friction — physics island for rubbing, scraping, dragging and
// rolling (docs/research report, P3).
//
// A probe (rigid mass, pressed down with `pressure` newtons) moves along the
// object at `speed` m/s. Every oversample:
//   normal    the probe rides a fractal surface profile, read as a *spatial*
//             wavetable at the current speed (so the texture's pitch follows
//             the speed); a peak follower lets a tip of `tip_mm` reach only
//             the bumps it can touch. Compression = probe - object surface +
//             profile, through the Hunt-Crossley law, so bumps become real
//             micro-impacts into the object's modes, and a light probe at
//             speed skips and chatters.
//   tangential (slide) elasto-plastic friction (Dupont et al.; as used for
//             sound by Avanzini, Serafin & Rocchesso 2005) with a Stribeck
//             curve between the sliding speed and the object's contact
//             velocity: stick-slip locks onto lightly damped modes (squeaks,
//             squeals) or stays a smooth rub, depending on mu_s / mu_d, the
//             Stribeck speed, pressure and damping. Normal force = the live
//             contact force, so bumps modulate the friction.
//   roll      no tangential friction; the followed profile is low-passed at
//             speed / (pi tip) (a rolling ball cannot enter narrow pits).
// Normal and tangential force are solved implicitly against the motion they
// cause, so light objects, hard contacts and stiff bristles stay stable.
// The same force drives the object modes, an optional support body and the
// noise continuum (bands decaying with the object's damping law).
// Implemented from the papers' equations; no code from GPL projects.

#include <algorithm>
#include <array>
#include <cmath>
#include <string>
#include <vector>

#include "native_nodes.hpp"
#include "node_base.hpp"
#include "physics_core.hpp"
#include "sonoforge/random.hpp"

namespace sonoforge::dsp {
namespace {

using physics::kJRef;
using physics::ModalBody;

constexpr int kTable = 64;
constexpr int kObjModes = 2 * kTable;
constexpr int kMaxSup = 8;
constexpr int kBands = 9;
constexpr int kProfile = 1 << 16;

enum Motion : int { kSlide = 0, kRoll = 1 };

enum P : uint32_t {
    kMotion, kSpeed, kPressure, kSpeedScale, kPressureScale,
    kDepth, kGrainMm, kRoughness, kTipMm, kProbeMass, kContactMs, kAlpha, kDissipation,
    kMuS, kMuD, kStribeck, kBristle, kBristleDampMs, kViscous, kFricNoise, kFricGain, kOversample,
    kObjectMass, kSource, kFundamental, kModeCount, kBaseT60, kInharm, kPitch, kDecay, kDampSlope, kTilt, kPolarity,
    kBeatHz, kBeatDepth, kRadiation,
    kNoiseDb, kNoiseDecay, kEarlyDb, kEarlyMs,
    kSupDb, kSupHz, kSupT60, kSupMass, kSupModes,
    kGainDb,
    kBand0,
    kTable0 = kBand0 + 3 * kBands,
    kParamCount = kTable0 + 3 * kTable
};
inline uint32_t mode_hz(int k) { return kTable0 + 3 * static_cast<uint32_t>(k); }
bool affects_modes(uint32_t i) { return (i >= kObjectMass && i <= kRadiation) || (i >= kSupDb && i <= kSupModes) || i >= kTable0; }
bool affects_noise(uint32_t i) { return (i >= kNoiseDb && i <= kEarlyMs) || (i >= kBand0 && i < kTable0); }

class PhysicsFriction final : public SegmentedNode {
public:
    explicit PhysicsFriction(uint64_t seed) : SegmentedNode(kParamCount), seed_(seed) {}

protected:
    bool on_prepare() override {
        // Three fractal-ish value-noise profiles (bump spacings of 4, 16 and
        // 64 cells), each normalised to unit rms; mixed at run time.
        for (int scale = 0; scale < 3; ++scale) {
            auto& t = profile_[static_cast<size_t>(scale)];
            t.assign(kProfile, 0.0f);
            const int step = 4 << (2 * scale);
            Random r(derive_seed(seed_, 0x70726f66ull + static_cast<uint64_t>(scale)));
            const int knots = kProfile / step;
            std::vector<double> v(static_cast<size_t>(knots));
            for (auto& x : v) x = r.next_unit() * 2.0 - 1.0;
            double ss = 0.0;
            for (int i = 0; i < kProfile; ++i) {
                const int a = i / step;
                const double u = static_cast<double>(i % step) / step;
                const double w = 0.5 - 0.5 * std::cos(kPi * u);
                const double y = v[static_cast<size_t>(a)] * (1 - w) + v[static_cast<size_t>((a + 1) % knots)] * w;
                t[static_cast<size_t>(i)] = static_cast<float>(y);
                ss += y * y;
            }
            const double rms = std::sqrt(ss / kProfile) + 1e-12;
            for (auto& y : t) y = static_cast<float>(y / rms);
        }
        speed_.configure(sample_rate(), 20.0);
        pressure_.configure(sample_rate(), 20.0);
        return true;
    }
    void on_reset() noexcept override {
        obj_.clear_state();
        sup_.clear_state();
        noise_.reset(derive_seed(seed_, 0x6e6f697365ull));
        Random r(derive_seed(seed_, 0x706f73ull));
        pos_ = r.next_unit() * 0.5;   // somewhere on the surface
        zp_ = vp_ = 0.0;
        z_ = bristle_ = slide_ = 0.0;
        contact_ = {};
        clock_ = 0;
        trace_ = trace_lp_ = surf_ = 0.0;
        touching_ = false;
        dc_x1_ = dc_y1_ = 0.0;
        fric_rng_.reseed(derive_seed(seed_, 0x66726963ull));
        speed_.reset(param(kSpeed) * param(kSpeedScale));
        pressure_.reset(param(kPressure) * param(kPressureScale));
        modes_dirty_ = noise_dirty_ = true;
        update_modes();
        update_noise();
    }
    void on_parameter(uint32_t i, double) noexcept override {
        if (i == kSpeed || i == kSpeedScale) speed_.set_target(param(kSpeed) * param(kSpeedScale));
        if (i == kPressure || i == kPressureScale) pressure_.set_target(param(kPressure) * param(kPressureScale));
        if (affects_modes(i)) modes_dirty_ = true;
        if (affects_noise(i)) noise_dirty_ = true;
    }

    void render(const NodeIO& io, uint32_t offset, uint32_t count) noexcept override {
        if (modes_dirty_) update_modes();
        if (noise_dirty_) update_noise();
        float* out = output_channel(io, 0, 0);
        float* fout = output_channel(io, 1, 0);
        const double sr = sample_rate();
        const int os = std::clamp(static_cast<int>(param(kOversample)), 1, 8);
        const bool sup_on = param(kSupDb) > -79.0;
        const auto& to = obj_.table(os);
        const auto& ts = sup_.table(os);
        const double dt = 1.0 / (sr * os);
        const bool roll = static_cast<int>(param(kMotion)) == kRoll;
        const double depth = param(kDepth);
        const double cell = param(kGrainMm) / 1000.0 / 4.0;   // finest bumps span 4 cells = grain
        const double rough = param(kRoughness);
        const double w_fine = rough, w_mid = 0.5, w_coarse = 1.0 - 0.7 * rough;
        const double wn = 1.0 / std::sqrt(w_fine * w_fine + w_mid * w_mid + w_coarse * w_coarse);
        const double tip = std::max(1e-6, param(kTipMm) / 1000.0);
        const double mp = param(kProbeMass);
        const double alpha = param(kAlpha);
        const physics::ContactLaw law{physics::hc_stiffness(param(kContactMs) / 1000.0, alpha, mp), alpha, param(kDissipation)};
        // Displacement per constant force over one step: object, everything.
        const double c_obj = obj_.compliance(to, obj_.phi, obj_.phi);
        const double c_sup = sup_on ? sup_.compliance(ts, sup_.phi, sup_.phi) : 0.0;
        const double c_all = c_obj + c_sup + 0.5 * dt * dt / mp;
        const double fgain = param(kFricGain);
        Bristle b;
        b.mus = param(kMuS);
        b.mud = std::min(param(kMuD), b.mus);
        b.vs = param(kStribeck);
        b.s0 = param(kBristle);
        b.s1 = b.s0 * param(kBristleDampMs) / 1000.0;
        b.s2 = param(kViscous);
        b.dt = dt;
        b.mobility = fgain * fgain * c_obj / dt;
        // White force noise: constant power per Hz, whatever the step rate
        // (sigma ~ 1/sqrt(dt); 1 at 4 x 48 kHz).
        const double s3 = param(kFricNoise) * std::sqrt(sr * os / 192000.0);
        const double gain = std::pow(10.0, param(kGainDb) / 20.0);
        const double fnorm = 1e-3 / kJRef;
        const double dc = std::exp(-kTwoPi * 20.0 / sr);
        for (uint32_t i = 0; i < count; ++i) {
            const double v = speed_.next();
            const double press = std::max(0.0, pressure_.next());
            double fsum = 0.0;
            double y_obj = obj_.disp(), y_sup = sup_on ? sup_.disp() : 0.0;
            for (int sub = 0; sub < os; ++sub) {
                // Surface profile under the probe (spatial wavetable).
                pos_ += v * dt;
                const double h = depth * wn * profile_at(pos_ / cell, w_fine, w_mid, w_coarse);
                // The tip follows the peaks: it climbs at most 45 degrees (it
                // cannot follow bumps steeper than that) and descends at most
                // depth/2 per tip length travelled.
                const double travel = std::fabs(v) * dt;
                trace_ = h > trace_ ? std::min(h, trace_ + travel) : std::max(trace_ - 0.5 * depth * travel / tip, h);
                double surf = trace_;
                if (roll) {   // a rolling ball low-passes the profile at v / (pi r)
                    const double fc = std::max(1.0, std::fabs(v) / (kPi * tip));
                    trace_lp_ += (1.0 - std::exp(-kTwoPi * fc * dt)) * (trace_ - trace_lp_);
                    surf = trace_lp_;
                }
                if (!touching_ && press > 0.0) {   // put the probe down on the surface
                    zp_ = y_obj + y_sup - surf_;
                    vp_ = 0.0;
                    contact_ = {};
                    touching_ = true;
                } else if (press <= 0.0 && touching_) {   // lifted off
                    contact_ = {};
                    touching_ = false;
                }
                surf_ = surf;
                // Everything moves freely for one step ...
                obj_.free_step(to);
                if (sup_on) sup_.free_step(ts);
                const double y_free = obj_.disp(), ys_free = sup_on ? sup_.disp() : 0.0;
                double fc = 0.0, ft = 0.0;
                if (touching_) {
                    zp_ += (vp_ + 0.5 * press / mp * dt) * dt;
                    vp_ += press / mp * dt;
                    // ... then the normal force (energy-conserving contact, see
                    // physics_core.hpp) and the friction force, constant over the
                    // step, are solved against the motion they cause.
                    const double d_free = zp_ - y_free - ys_free + surf;
                    const double noise = !roll && s3 > 0.0 ? s3 * static_cast<double>(fric_rng_.next_bipolar()) : 0.0;
                    const double u_free = v - fgain * (y_free - y_obj) / dt;   // sliding speed without contact forces
                    physics::ContactState next;
                    double z = z_;
                    // Friction depends on the normal force and pushes the same
                    // modes. Predict it as slope x fc + rest (Coulomb: the
                    // bristles carry a slowly changing share of fc), solve fc
                    // with that, then ft; repeat only if the prediction was off.
                    const double coupling = c_obj * fgain;
                    double slope = 0.0, rest = 0.0;
                    if (!roll && coupling > 0.0 && contact_.f > 1e-9) {
                        slope = std::max(bristle_ / contact_.f, -0.8 * c_all / coupling);
                        rest = bristle_ - slope * contact_.f + b.s2 * slide_ +
                               noise * std::sqrt(std::min(std::fabs(slide_), std::fabs(v)) * contact_.f);
                    }
                    for (int sweep = 0; sweep < 4; ++sweep) {
                        next = physics::solve_contact(law, contact_, d_free - coupling * rest, c_all + coupling * slope, dt);
                        fc = next.f;
                        if (roll) break;
                        const double guess = slope * fc + rest;
                        z = z_;
                        if (fc > 1e-9) {
                            ft = b.solve(z, bristle_, slide_, fc, u_free - coupling * fc / dt, v, noise, guess);
                        } else {
                            ft = bristle_ = z = 0.0;
                        }
                        // Done when the correction would shift fc by < 1 %.
                        if (std::fabs(coupling * (ft - guess)) <= 1e-2 * c_all * fc) break;
                        slope = fc > 1e-9 ? std::max(bristle_ / fc, -0.8 * c_all / coupling) : 0.0;
                        rest = ft - slope * fc;
                    }
                    contact_ = next;
                    z_ = z;
                    vp_ -= fc / mp * dt;
                    zp_ -= 0.5 * fc / mp * dt * dt;
                } else {
                    z_ = bristle_ = slide_ = 0.0;
                }
                if (touching_) {
                    obj_.push(to, obj_.phi, fc + fgain * ft);
                    if (sup_on) sup_.push(ts, sup_.phi, fc);
                }
                y_obj = y_free + c_obj * (fc + fgain * ft);
                y_sup = ys_free + c_sup * fc;
                fsum += (fc + std::fabs(ft)) * fnorm;
            }
            double fn = fsum / os;
            double yout = obj_.output() + (sup_on ? sup_.output() : 0.0);
            if (noise_.on()) yout += noise_.sample(fn);
            if (!(std::fabs(yout) < 1e12)) {   // last resort, also catches NaN
                silence();
                yout = fn = 0.0;
            }
            // DC blocker: the static pressure deflects the modes.
            const double yy = yout - dc_x1_ + dc * dc_y1_;
            dc_x1_ = yout;
            dc_y1_ = yy;
            if (out != nullptr) out[offset + i] = static_cast<float>(physics::output_guard(yy * gain));
            if (fout != nullptr) fout[offset + i] = static_cast<float>(physics::output_guard(fn));
            if ((++clock_ & 255u) == 0) {   // on the node's own clock: independent of the block size
                obj_.flush_denormals();
                sup_.flush_denormals();
                noise_.flush();
                if (std::fabs(dc_y1_) < 1e-25) dc_y1_ = 0.0;
            }
        }
    }

private:
    // Elasto-plastic friction force (Dupont et al.) of one step.
    struct Bristle {
        double mus = 0, mud = 0, vs = 0.05, s0 = 1e5, s1 = 0, s2 = 0;
        double dt = 1e-5;
        double mobility = 0;   // how much the object's sliding speed gives way per unit of friction force

        // Bristle force at sliding speed u; z: deflection before -> after.
        double bristle(double& z, double fc, double u) const noexcept {
            const double fs = mus * fc, fk = mud * fc;
            const double z0 = z, zmax = fs / s0;
            const double sg = u >= 0.0 ? 1.0 : -1.0;
            const double e2 = (u / vs) * (u / vs);
            const double zss = sg * (fk + (e2 < 40.0 ? (fs - fk) * std::exp(-e2) : 0.0)) / s0;
            if (std::fabs(zss) < 1e-15) {   // no friction at this speed: nothing holds the bristles
                z = 0.0;
                return 0.0;
            }
            const double zba = 0.7 * sg * fk / s0;
            double a = 0.0;
            if ((z0 >= 0.0) == (u >= 0.0) && std::fabs(z0) >= std::fabs(zba)) {
                a = std::fabs(z0) >= std::fabs(zss) ? 1.0 : 0.5 + 0.5 * std::sin(kPi * (z0 - 0.5 * (zss + zba)) / (zss - zba));
            }
            // z' = u (1 - a z / zss): exact exponential step towards zss / a
            // (the rate reaches 1e5..1e7 1/s).
            const double lam = a * u / zss;   // >= 0
            if (lam * dt < 1e-7) {
                z = z0 + u * dt;
            } else {
                const double zstar = zss / a;
                z = zstar + (z0 - zstar) * std::exp(-lam * dt);
            }
            // Bristles cannot carry more than the static limit; the mean over
            // the step does the work.
            z = std::clamp(z, -zmax, zmax);
            return std::clamp(s0 * 0.5 * (z0 + z) + s1 * (z - z0) / dt, -fs, fs);
        }
        // Friction force F = bristle(u) + s2 u + noise with u = u_free - mobility F,
        // i.e. the root of a function that is negative at one end of the
        // bracket (bristle = -fs) and positive at the other. `guess`: expected F.
        // Also returns the bristle force h and the sliding speed u.
        // The noise takes its power from the drive (speed v): vibration of the
        // object alone cannot feed it.
        double solve(double& z, double& h, double& u, double fc, double u_free, double v, double noise, double guess) const noexcept {
            const double z0 = z, n = noise * std::sqrt(std::min(std::fabs(u_free), std::fabs(v)) * fc);
            const double den = 1.0 + mobility * s2, fs = mus * fc;
            const double mid = (u_free - mobility * n) / den, half = mobility * fs / den;
            auto force = [&](double u) noexcept {
                z = z0;
                return bristle(z, fc, u);
            };
            double lo = mid - half, hi = mid + half;
            u = std::clamp(u_free - mobility * guess, lo, hi);
            h = force(u);
            const double tol = 1e-5 * (std::fabs(u_free) + vs);
            double res = u - mid + mobility / den * h;
            if (std::fabs(res) > tol) {
                // Regula falsi (Illinois) inside the bracket.
                double rlo = 0.0, rhi = 0.0;
                bool klo = false, khi = false;   // end value measured yet?
                int side = 0;
                for (int it = 0; it < 50 && std::fabs(res) > tol && hi - lo > 1e-3 * tol; ++it) {
                    if (res > 0.0) {
                        hi = u; rhi = res; khi = true;
                        if (side == 1) rlo *= 0.5;
                        side = 1;
                    } else {
                        lo = u; rlo = res; klo = true;
                        if (side == -1) rhi *= 0.5;
                        side = -1;
                    }
                    double next = klo && khi ? lo - rlo * (hi - lo) / (rhi - rlo) : u - res;
                    if (!(next > lo && next < hi)) next = 0.5 * (lo + hi);
                    u = next;
                    h = force(u);
                    res = u - mid + mobility / den * h;
                }
            }
            return h + s2 * u + n;
        }
    };

    void silence() noexcept {
        obj_.clear_state();
        sup_.clear_state();
        noise_.clear();
        contact_ = {};
        touching_ = false;
        z_ = bristle_ = slide_ = 0.0;
        dc_x1_ = dc_y1_ = 0.0;
    }

    double profile_at(double x, double wf, double wm, double wc) const noexcept {
        const double ip = std::floor(x);
        const double frac = x - ip;
        auto at = [&](size_t t, long long idx) {
            const auto& tab = profile_[t];
            const size_t a = static_cast<size_t>(((idx % kProfile) + kProfile) % kProfile);
            const size_t b = (a + 1) % kProfile;
            return static_cast<double>(tab[a]) * (1.0 - frac) + static_cast<double>(tab[b]) * frac;
        };
        const auto idx = static_cast<long long>(ip);
        return wf * at(0, idx) + wm * at(1, idx) + wc * at(2, idx);
    }

    void update_modes() noexcept {
        modes_dirty_ = false;
        const double sr = sample_rate();
        physics::ObjectSpec spec;
        spec.source = static_cast<int>(param(kSource));
        spec.count = static_cast<int>(param(kModeCount));
        spec.fundamental = param(kFundamental);
        spec.base_t60 = param(kBaseT60);
        spec.inharm = param(kInharm);
        spec.pitch = param(kPitch);
        spec.decay = param(kDecay);
        spec.slope = param(kDampSlope);
        spec.tilt = param(kTilt);
        spec.radius = param(kRadiation);
        spec.beat_hz = param(kBeatHz);
        spec.beat_depth = param(kBeatDepth);
        spec.mass = param(kObjectMass);
        spec.polarity = static_cast<uint64_t>(param(kPolarity));
        // An edit while the probe is down: every mode keeps its energy, the
        // probe moves along with the surface (its compression stays).
        const auto surface = [this] { return obj_.disp() + (param(kSupDb) > -79.0 ? sup_.disp() : 0.0); };
        const double y_before = surface();
        const auto w_before = obj_.w;
        const int n_before = obj_.n;
        physics::build_object(obj_, sign_, spec, [this](int k) {
            return physics::TableMode{param(mode_hz(k)), param(mode_hz(k) + 1), param(mode_hz(k) + 2)};
        }, sr);
        obj_.compute(sr);
        obj_.compute_output(kJRef);
        if (obj_.n == n_before) obj_.keep_energy(w_before);
        else obj_.clear_beyond(std::min(n_before, obj_.n));
        physics::SupportSpec sup;
        sup.db = param(kSupDb);
        sup.hz = param(kSupHz);
        sup.t60 = param(kSupT60);
        sup.mass = param(kSupMass);
        sup.modes = static_cast<int>(param(kSupModes));
        physics::build_support(sup_, sup, sr, kJRef);
        zp_ += surface() - y_before;
        law_.fit(obj_);
        noise_dirty_ = true;
    }
    void update_noise() noexcept {
        noise_dirty_ = false;
        physics::NoiseLayer::Settings s;
        for (int k = 0; k < kBands; ++k) {
            s.db[static_cast<size_t>(k)] = param(kBand0 + 3 * static_cast<uint32_t>(k));
            s.ms[static_cast<size_t>(k)] = param(kBand0 + 3 * static_cast<uint32_t>(k) + 1);
            s.early[static_cast<size_t>(k)] = param(kBand0 + 3 * static_cast<uint32_t>(k) + 2);
        }
        s.level_db = param(kNoiseDb);
        s.decay_scale = param(kNoiseDecay);
        s.early_db = param(kEarlyDb);
        s.early_ms = param(kEarlyMs);
        noise_.update(s, law_, sample_rate());
    }

    uint64_t seed_;
    std::array<std::vector<float>, 3> profile_;
    ModalBody<kObjModes> obj_;
    ModalBody<kMaxSup> sup_;
    std::array<double, kObjModes> sign_{};
    physics::DampingLaw law_;
    physics::NoiseLayer noise_;
    Random fric_rng_;
    LinearSmoother speed_, pressure_;
    physics::ContactState contact_;
    double pos_ = 0, zp_ = 0, vp_ = 0, z_ = 0;
    double bristle_ = 0, slide_ = 0;   // bristle force and sliding speed of the last step
    double trace_ = 0, trace_lp_ = 0, surf_ = 0;
    uint64_t clock_ = 0;
    bool touching_ = false;
    bool modes_dirty_ = true, noise_dirty_ = true;
    double dc_x1_ = 0, dc_y1_ = 0;
};

}  // namespace

NodeDescriptor make_physics_friction_descriptor() {
    NodeDescriptor d;
    d.type = "sf.physics.friction";
    d.node_version = 1;
    d.label = "Physical Friction";
    d.category = "physics";
    d.description =
        "Physics island: a probe pressed onto a modal object slides or rolls over a fractal surface (Hunt-Crossley "
        "normal contact) with elasto-plastic stick-slip friction. Automate speed and pressure for gestures.";
    d.ports = {audio_out("audio_out", 1), audio_out("force_out", 1, "Normalised contact force")};
    auto f = [](const char* id, const char* label, const char* unit, double def, double lo, double hi,
                const char* map = "linear", const char* desc = "") {
        return float_param(id, label, unit, def, lo, hi, map, 0.0, UpdateRate::Block, desc);
    };
    d.parameters = {
        enum_param("motion", "Motion", {"slide", "roll"}, 0, false),
        float_param("speed", "Speed", "m/s", 0.2, 0.0, 3.0, "linear", 20.0, UpdateRate::Sample, "Sliding / rolling speed."),
        float_param("pressure", "Pressure", "N", 5.0, 0.0, 100.0, "linear", 20.0, UpdateRate::Sample, "Normal force; 0 = lifted."),
        f("speed_scale", "Speed scale", "ratio", 1.0, 0.01, 10.0, "log", "Multiplies speed (keeps an automated gesture's shape)."),
        f("pressure_scale", "Pressure scale", "ratio", 1.0, 0.01, 10.0, "log"),
        f("texture_depth", "Texture depth", "m", 2e-5, 1e-8, 1e-3, "log", "Surface profile amplitude."),
        f("grain_mm", "Grain diameter", "mm", 0.5, 0.01, 20.0, "log", "Spacing of the finest surface bumps."),
        f("roughness", "Roughness", "normalized", 0.5, 0.0, 1.0, "linear", "Weight of fine vs coarse bumps."),
        f("tip_mm", "Tip size", "mm", 0.5, 0.01, 50.0, "log", "Probe / ball size: larger cannot reach narrow pits."),
        f("probe_mass", "Tip mass", "kg", 0.05, 0.0005, 20.0, "log"),
        f("contact_ms", "Contact duration", "ms", 0.5, 0.01, 50.0, "log", "Contact hardness (time of a 1 m/s hit)."),
        f("contact_alpha", "Contact exponent", "ratio", 1.5, 1.0, 4.0),
        f("dissipation", "Contact dissipation", "s/m", 0.5, 0.0, 10.0),
        f("mu_static", "Static friction", "ratio", 0.6, 0.0, 2.0, "linear", "mu_s > mu_d with a small Stribeck speed = stick-slip."),
        f("mu_dynamic", "Dynamic friction", "ratio", 0.35, 0.0, 2.0),
        f("stribeck_speed", "Stribeck speed", "m/s", 0.05, 0.0005, 1.0, "log"),
        f("bristle_stiffness", "Bristle stiffness", "N/m", 1e5, 100.0, 1e8, "log"),
        f("bristle_damping_ms", "Bristle damping", "ms", 0.05, 0.0, 5.0),
        f("viscous", "Viscous friction", "N s/m", 0.5, 0.0, 100.0, "linear"),
        f("friction_noise", "Friction noise", "normalized", 0.1, 0.0, 5.0),
        f("friction_coupling", "Tangential coupling", "ratio", 1.0, 0.0, 2.0, "linear", "How strongly the tangential force drives the modes."),
        int_param("oversample", "Oversampling", "x", 4, 1, 8, false),
        f("object_mass", "Object mass", "kg", 0.5, 0.001, 100.0, "log"),
        enum_param("source", "Mode source", {"table", "harmonic", "bar", "membrane", "bell"}, 0, false),
        f("fundamental_hz", "Fundamental", "Hz", 300.0, 20.0, 12000.0, "log"),
        int_param("mode_count", "Modes", "count", 16, 0, kTable, false, "0 = no modal sound."),
        f("base_t60", "Base T60", "s", 0.5, 0.005, 30.0, "log"),
        f("inharmonicity", "Inharmonicity", "normalized", 0.0, 0.0, 1.0),
        f("pitch_scale", "Pitch scale", "ratio", 1.0, 0.25, 4.0, "log"),
        f("decay_scale", "Decay scale", "ratio", 1.0, 0.05, 20.0, "log"),
        f("damping_slope", "Damping slope", "1/s per kHz", 0.0, 0.0, 200.0),
        f("tilt_db_oct", "Spectral tilt", "dB/oct", 0.0, -12.0, 12.0),
        int_param("polarity_seed", "Mode shape signs", "seed", 1, 0, 999, false),
        f("beat_hz", "Beat rate", "Hz", 0.0, 0.0, 20.0),
        f("beat_depth", "Beat depth", "normalized", 1.0, 0.0, 1.0),
        f("radiation_size_m", "Radiating size", "m", 0.0, 0.0, 2.0),
        f("noise_db", "Noise layer level", "dB", 0.0, -60.0, 40.0),
        f("noise_decay_scale", "Noise decay scale", "ratio", 1.0, 0.05, 20.0, "log"),
        f("noise_early_db", "Noise transient level", "dB", -80.0, -80.0, 40.0),
        f("noise_early_ms", "Noise transient T60", "ms", 6.0, 0.5, 80.0, "log"),
        f("support_db", "Support level", "dB", -80.0, -80.0, 40.0),
        f("support_hz", "Support fundamental", "Hz", 150.0, 20.0, 4000.0, "log"),
        f("support_t60", "Support T60", "s", 0.15, 0.005, 10.0, "log"),
        f("support_mass", "Support mass", "kg", 20.0, 0.01, 1000.0, "log"),
        int_param("support_modes", "Support modes", "count", 6, 1, kMaxSup, false),
        f("gain_db", "Gain", "dB", 0.0, -60.0, 60.0),
    };
    static const char* bands[kBands] = {"63", "125", "250", "500", "1k", "2k", "4k", "8k", "16k"};
    for (int k = 0; k < kBands; ++k) {
        const std::string n = bands[k];
        d.parameters.push_back(float_param("noise" + n + "_db", "Noise " + n + " Hz", "dB", -80.0, -80.0, 20.0, "linear", 0.0,
                                           UpdateRate::Block, "-80 = band off"));
        d.parameters.push_back(float_param("noise" + n + "_ms", "Noise " + n + " Hz T60", "ms", 0.0, 0.0, 5000.0, "linear", 0.0,
                                           UpdateRate::Block, "0 = follow the object's damping law"));
        d.parameters.push_back(float_param("noise" + n + "_early_db", "Noise " + n + " Hz transient", "dB", 0.0, -40.0, 40.0, "linear",
                                           0.0, UpdateRate::Block, "Offset of this band's early residual (on top of noise_early_db)"));
    }
    for (int k = 0; k < kTable; ++k) {
        const std::string n = std::to_string(k + 1);
        d.parameters.push_back(float_param("mode" + n + "_hz", "Mode " + n + " frequency", "Hz", 300.0 * (k + 1), 20.0, 20000.0,
                                           "log", 0.0, UpdateRate::Block));
        d.parameters.push_back(float_param("mode" + n + "_t60", "Mode " + n + " T60", "s", 0.3, 0.002, 30.0, "log", 0.0,
                                           UpdateRate::Block));
        d.parameters.push_back(float_param("mode" + n + "_db", "Mode " + n + " level", "dB", std::max(-80.0, -3.0 * k), -80.0,
                                           20.0, "linear", 0.0, UpdateRate::Block));
    }
    d.factory = [](const NodeCreateContext& ctx) { return std::make_unique<PhysicsFriction>(ctx.node_seed); };
    return d;
}

}  // namespace sonoforge::dsp
