// sf.physics.liquid — liquid sounds from bubble acoustics.
//
// Almost everything we hear from water is the ringing of freshly formed air
// bubbles (Minnaert 1933): a bubble of radius r oscillates at
//   f0 = 3.26 / r  (Hz, r in m; ~3.3 kHz for 1 mm)
// and its amplitude decays as exp(-d t) with (r in m, d in 1/s)
//   d(r) = 0.13 / r + 0.0072 r^-3/2.
// First term, radiation: d = pi f0 delta with delta = w0 r / c_water =
// 2 pi 3.26 / 1481 = 0.0138, i.e. 0.142 / r. Second, heat conduction:
// delta = 4.5e-4 sqrt(f0), i.e. 0.0083 r^-3/2. (The coefficients used are those
// of van den Doel, "Physically based models for liquid sounds", ACM TAP 2005.)
// Because it rises towards the surface it chirps up, f(t) = f0 (1 + xi d t),
// xi ~ 0.1: +10 % per e-fold of decay at every size.
// Liquid sounds differ mainly in *how many bubbles of which sizes appear
// when*, plus the impact of drops on the surface:
//   drip    one drop per trigger (or `rate` per second): surface click + one bubble
//   pour    a dense Poisson stream of bubbles; optional vessel resonance that
//           rises as the vessel fills. The air column is closed by the water
//           and open at the top: f_n = n c / 4L, n = 1, 3, 5. The open end
//           loses energy by radiation, (ka)^2 ~ n^2 per round trip, so
//           Q_n = Q / n and the peak gain (1 + R) / (1 - R), R = reflection at
//           the open end, falls roughly as n^-1.6 for glasses and jugs
//           (ka ~ 0.4 at n = 1).
//   stream  brook / tap: very dense, wide size range, plus turbulent hiss
//   rain    drops on water: many surface clicks, only some entrain a bubble
//   splash  per trigger: a burst of bubbles of all sizes, decaying
//   fizz    carbonation / boiling: many tiny bubbles
// The flow of the continuous patterns surges and ebbs (unsteady_db). Each drop
// has its own size: a larger drop hits harder, longer and duller.
// Up to 160 bubbles ring at once (the quietest is recycled). Seeded, sample
// accurate, block-size independent, no allocation after prepare().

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

constexpr int kMaxBubbles = 160;
constexpr int kMaxClicks = 24;
constexpr int kVesselModes = 3;   // n = 1, 3, 5

enum Pattern : int { kDrip, kPour, kStream, kRain, kSplash, kFizz };
enum P : uint32_t { kPattern, kRate, kRadiusMin, kRadiusMax, kSizeSlope, kRise, kBubbleDb, kImpactDb, kHissDb,
                    kBubbleProb, kVesselHz, kVesselQ, kFillTime, kSplashCount, kSplashMs, kGainDb,
                    kVesselHarmonics, kDropVariation, kUnsteadyDb, kUnsteadyHz, kParamCount };

class Liquid final : public SegmentedNode {
public:
    explicit Liquid(uint64_t seed) : SegmentedNode(kParamCount), seed_(seed) {}

protected:
    bool on_prepare() override {
        rate_.configure(sample_rate(), 30.0);
        return true;
    }
    void on_reset() noexcept override {
        for (auto& b : bubbles_) b = Bubble{};
        for (auto& c : clicks_) c = Click{};
        clock_ = 0;
        retune_ = true;
        rng_.reseed(derive_seed(seed_, 0x6c697175ull));
        noise_.reseed(derive_seed(seed_, 0x6e6f6973ull));
        hiss_rng_.reseed(derive_seed(seed_, 0x68697373ull));
        clicks_on_ = false;
        flow_.configure(param(kUnsteadyHz), sample_rate());
        flow_.reset(derive_seed(seed_, 0x666c6f77ull));
        hiss_.set(3000.0, 0.7, sample_rate());
        hiss_.ic1 = hiss_.ic2 = 0.0;
        for (auto& v : vessel_) v.ic1 = v.ic2 = 0.0;
        splash_left_ = 0;
        rate_.reset(param(kRate));
    }
    void on_parameter(uint32_t i, double v) noexcept override {
        if (i == kRate) rate_.set_target(v);
        else retune_ = true;   // vessel switched on or changed between grid points
    }
    void on_trigger(uint32_t, uint64_t event_id) noexcept override {
        Random r(derive_seed(seed_, event_id));
        const int pattern = static_cast<int>(param(kPattern));
        if (pattern == kSplash) {
            splash_left_ = std::clamp(static_cast<int>(param(kSplashCount)), 1, 400);
            splash_total_ = splash_left_;
            splash_clock_ = 0;
            impact(r, 4.0);
        } else {
            drop(r, 1.0);
        }
    }

    void render(const NodeIO& io, uint32_t offset, uint32_t count) noexcept override {
        float* out = output_channel(io, 0, 0);
        if (out == nullptr) return;
        const double sr = sample_rate();
        const int pattern = static_cast<int>(param(kPattern));
        const double bubble_gain = std::pow(10.0, param(kBubbleDb) / 20.0);
        const double hiss_gain = param(kHissDb) <= -79.0 ? 0.0 : std::pow(10.0, param(kHissDb) / 20.0);
        const double gain = std::pow(10.0, param(kGainDb) / 20.0);
        const double vessel0 = param(kVesselHz);
        const double harmonics = param(kVesselHarmonics);
        const double ng = white_noise_gain(sr);
        const double unsteady = pattern == kDrip || pattern == kSplash ? 0.0 : param(kUnsteadyDb);
        flow_.configure(param(kUnsteadyHz), sr);
        for (uint32_t i = 0; i < count; ++i) {
            const double m = flow_.next();
            const double rate = std::max(0.0, rate_.next()) * (unsteady > 0.0 ? lognormal_rate(unsteady, m) : 1.0);
            // Spontaneous events (continuous patterns, or drip / rain at `rate`).
            if (pattern != kSplash && rate > 0.0) {
                const double p = rate / sr;
                if (rng_.next_unit() < p) {
                    if (pattern == kDrip || pattern == kRain) drop(rng_, pattern == kRain ? 0.35 + 0.65 * rng_.next_unit() : 1.0);
                    else spawn(rng_, 1.0);
                }
            }
            if (splash_left_ > 0) {   // burst: bubble rate falls off over splash_ms
                const double t = static_cast<double>(splash_clock_++) / sr;
                const double tau = param(kSplashMs) / 1000.0;
                const double expected = splash_total_ / (tau * sr) * std::exp(-t / tau);
                if (rng_.next_unit() < expected) {
                    spawn(rng_, std::exp(-t / tau));
                    --splash_left_;
                }
                if (t > 8.0 * tau) splash_left_ = 0;
            }
            // Bubbles.
            double y = 0.0;
            for (auto& b : bubbles_) {
                if (!b.on) continue;
                const double f = b.f0 * (1.0 + b.chirp * b.t);
                b.phase += f / sr;
                b.phase -= std::floor(b.phase);
                y += b.amp * std::sin(kTwoPi * b.phase);
                b.amp *= b.decay;
                b.t += 1.0 / sr;
                if (b.amp < 1e-6 || f > 0.45 * sr) b.on = false;
            }
            y *= bubble_gain;
            // Surface impact clicks (short low-passed noise bursts, one per drop).
            if (clicks_on_) {
                clicks_on_ = false;
                for (auto& c : clicks_) {
                    if (c.env <= 0.0 && c.lp == 0.0) continue;
                    c.lp += c.a * (ng * static_cast<double>(noise_.next_bipolar()) * c.env - c.lp);
                    y += c.lp;
                    c.env *= c.decay;
                    if (c.env < 1e-7 && std::fabs(c.lp) < 1e-7) c = Click{};
                    else clicks_on_ = true;
                }
            }
            // Turbulent hiss (streams): follows the flow.
            if (hiss_gain > 0.0) {
                y += hiss_gain * 0.3 * (unsteady > 0.0 ? lognormal_gain(unsteady, m) : 1.0) *
                     hiss_.band(ng * static_cast<double>(hiss_rng_.next_bipolar()));
            }
            // Vessel resonance (pouring into a container): rises as it fills.
            if (vessel0 > 0.0) {
                if (retune_ || (clock_ & 63u) == 0) {
                    retune_ = false;
                    const double fill = std::min(0.9, static_cast<double>(clock_) / sr / std::max(0.1, param(kFillTime)));
                    for (int k = 0; k < kVesselModes; ++k) {   // air column L(1 - fill)
                        const double n = 2.0 * k + 1.0, f = n * vessel0 / (1.0 - fill);
                        vessel_[static_cast<size_t>(k)].set(f, std::max(0.5, param(kVesselQ) / n), sr);
                        vessel_gain_[static_cast<size_t>(k)] = f < 0.4 * sr || k == 0 ? std::pow(n, -1.6) : 0.0;
                    }
                }
                double col = vessel_[0].band(y);
                for (size_t k = 1; k < kVesselModes; ++k) col += harmonics * vessel_gain_[k] * vessel_[k].band(y);
                y = 0.35 * y + 2.0 * col;
            }
            out[offset + i] = static_cast<float>(soft_ceiling(y * gain));
            ++clock_;
        }
        hiss_.flush();
        for (auto& v : vessel_) v.flush();
    }

private:
    struct Bubble {
        bool on = false;
        double f0 = 0, d = 0, chirp = 0, amp = 0, decay = 1, phase = 0, t = 0;
    };
    struct Click {
        double env = 0.0, lp = 0.0, decay = 0.0, a = 0.0;
    };

    double sample_radius(Random& r) const noexcept {
        // p(r) ~ r^-slope between r_min and r_max (inverse CDF).
        const double a = param(kRadiusMin) / 1000.0, b = std::max(a * 1.0001, param(kRadiusMax) / 1000.0);
        const double s = param(kSizeSlope), u = r.next_unit();
        if (std::fabs(s - 1.0) < 1e-6) return a * std::pow(b / a, u);
        const double e = 1.0 - s;
        return std::pow(std::pow(a, e) + u * (std::pow(b, e) - std::pow(a, e)), 1.0 / e);
    }

    void spawn(Random& r, double strength) noexcept {
        const double rad = sample_radius(r);
        // Larger bubbles radiate more (amplitude ~ r), with natural variation.
        const double amp = strength * (rad / 0.002) * (0.5 + r.next_unit()) * 0.2;
        // Free voice, else the one that has decayed furthest; a newcomer
        // quieter than everything ringing is dropped instead.
        Bubble* slot = &bubbles_[0];
        for (auto& c : bubbles_) {
            if (!c.on) {
                slot = &c;
                break;
            }
            if (c.amp < slot->amp) slot = &c;
        }
        if (slot->on && slot->amp >= amp) return;
        Bubble& b = *slot;
        b.on = true;
        b.f0 = 3.26 / rad;
        b.d = 0.13 / rad + 0.0072 * std::pow(rad, -1.5);
        b.chirp = param(kRise) * b.d;
        b.decay = std::exp(-b.d / sample_rate());
        b.amp = amp;
        b.phase = 0.0;
        b.t = 0.0;
    }

    // One drop (or object) hitting the surface. Relative drop size u is
    // log-normal; the contact lasts ~ u / v, so big drops are longer and
    // duller; the peak pressure grows with the area hit.
    void impact(Random& r, double strength) noexcept {
        const double base = std::pow(10.0, param(kImpactDb) / 20.0) * strength * 0.5;
        const double var = param(kDropVariation);
        const double u = std::exp(std::clamp(0.3 * var * next_gaussian(r), -1.2, 1.2));
        const double level = std::exp(0.12 * var * next_gaussian(r));
        const double lp = std::exp(0.2 * var * next_gaussian(r));
        if (param(kImpactDb) <= -79.0) return;
        Click* slot = &clicks_[0];
        for (auto& c : clicks_) {
            if (c.env < slot->env) slot = &c;
        }
        const double sr = sample_rate();
        *slot = Click{};
        slot->env = base * u * level;
        slot->decay = std::exp(-1.0 / (0.0006 * u * sr));
        slot->a = 1.0 - std::exp(-kTwoPi * std::min(0.45 * sr, 6000.0 * lp / u) / sr);
        clicks_on_ = true;
    }

    void drop(Random& r, double strength) noexcept {
        impact(r, strength);
        if (r.next_unit() < param(kBubbleProb)) spawn(r, strength);
    }

    uint64_t seed_;
    std::array<Bubble, kMaxBubbles> bubbles_{};
    std::array<Click, kMaxClicks> clicks_{};
    bool clicks_on_ = false;
    uint64_t clock_ = 0;
    bool retune_ = true;   // recompute filter coefficients at the next sample
    Random rng_, noise_, hiss_rng_;
    Unsteadiness flow_;
    LinearSmoother rate_;
    physics::Svf hiss_;
    std::array<physics::Svf, kVesselModes> vessel_{};
    std::array<double, kVesselModes> vessel_gain_{};
    int splash_left_ = 0, splash_total_ = 1;
    uint64_t splash_clock_ = 0;
};

}  // namespace

NodeDescriptor make_physics_liquid_descriptor() {
    NodeDescriptor d;
    d.type = "sf.physics.liquid";
    d.node_version = 1;
    d.label = "Liquid (bubbles)";
    d.category = "physics";
    d.description = "Liquid sounds from Minnaert bubble resonance (van den Doel 2005): drip, pour, stream, rain, splash, fizz.";
    d.ports = {event_in("trigger"), audio_out("audio_out", 1)};
    auto f = [](const char* id, const char* label, const char* unit, double def, double lo, double hi,
                const char* map = "linear", const char* desc = "") {
        return float_param(id, label, unit, def, lo, hi, map, 0.0, UpdateRate::Block, desc);
    };
    d.parameters = {
        enum_param("pattern", "Pattern", {"drip", "pour", "stream", "rain", "splash", "fizz"}, 1, false),
        float_param("rate", "Event rate", "1/s", 40.0, 0.0, 5000.0, "log", 30.0, UpdateRate::Sample,
                    "Bubbles (pour/stream/fizz) or drops (drip/rain) per second; 0 = only triggers."),
        f("radius_min_mm", "Smallest bubble radius", "mm", 0.6, 0.1, 20.0, "log"),
        f("radius_max_mm", "Largest bubble radius", "mm", 4.0, 0.1, 30.0, "log"),
        f("size_slope", "Size distribution slope", "ratio", 2.0, 0.0, 5.0, "linear", "p(r) ~ r^-slope: larger = mostly small bubbles."),
        f("rise", "Pitch rise", "ratio", 0.1, 0.0, 1.0, "linear", "Pitch rise of a rising bubble (xi; 0.1 sounds most natural)."),
        f("bubble_db", "Bubble level", "dB", 0.0, -60.0, 24.0),
        f("impact_db", "Water impact level", "dB", -12.0, -80.0, 24.0, "linear", "Surface click of each drop / splash."),
        f("hiss_db", "Turbulent hiss", "dB", -80.0, -80.0, 12.0, "linear", "Broadband turbulence (streams, taps); -80 = off."),
        f("bubble_probability", "Bubble probability", "ratio", 0.6, 0.0, 1.0, "linear", "drip / rain: chance that a drop entrains a bubble."),
        f("vessel_hz", "Vessel resonance", "Hz", 0.0, 0.0, 4000.0, "linear", "pour: air-column resonance of the empty vessel (0 = off)."),
        f("vessel_q", "Resonance Q", "ratio", 6.0, 0.5, 40.0, "log"),
        f("fill_time_s", "Time to fill", "s", 6.0, 0.1, 60.0, "log", "The resonance rises as the vessel fills."),
        int_param("splash_count", "Splash bubbles", "count", 120, 1, 400, false),
        f("splash_ms", "Splash duration", "ms", 120.0, 5.0, 2000.0, "log"),
        f("gain_db", "Gain", "dB", 0.0, -60.0, 40.0),
        f("vessel_harmonics", "Vessel harmonics", "ratio", 1.0, 0.0, 4.0, "linear", "3rd and 5th air-column resonances (1 = tube open at the top, 0 = off)."),
        f("drop_variation", "Drop variation", "ratio", 1.0, 0.0, 2.0, "linear", "Drop-to-drop variation of size, level and colour of the surface click."),
        f("unsteady_db", "Stream unsteadiness", "dB", 1.0, 0.0, 12.0, "linear", "Std of the flow (level) of continuous patterns; 0 = steady."),
        f("unsteady_hz", "Fluctuation rate", "Hz", 1.0, 0.05, 20.0, "log"),
    };
    d.factory = [](const NodeCreateContext& ctx) { return std::make_unique<Liquid>(ctx.node_seed); };
    return d;
}

}  // namespace sonoforge::dsp
