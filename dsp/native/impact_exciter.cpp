// sf.excitation.impact — event-triggered contact excitation.
//
// On every trigger the node emits a half-sine contact pulse of `contact_ms`
// (unit area x energy, so low resonator modes respond with amplitude ~energy
// regardless of contact time) plus a short lowpassed noise burst that excites
// higher modes. Longer contact = softer = darker, as with a real mallet.
//
// Rebounds (bounces) follow the restitution law, optionally with seeded random
// variation per rebound (`bounce_jitter`: real objects land on corners and
// edges, so gaps and strengths are not exactly geometric). `debris` adds a
// shower of small seeded random contacts after the hit (breaking, rattling,
// fragments settling), denser right after the impact.

#include <algorithm>
#include <array>
#include <cmath>

#include "native_nodes.hpp"
#include "node_base.hpp"
#include "sonoforge/random.hpp"

namespace sonoforge::dsp {
namespace {

enum Param : uint32_t { kContactMs, kEnergy, kBrightness, kNoiseMix, kBounces, kBounceGapMs, kRestitution,
                        kBounceSoftening, kBounceJitter, kDebris, kDebrisMs, kDebrisEnergy, kParamCount };

constexpr int kMaxDebris = 64;

class ImpactExciter final : public SegmentedNode {
public:
    explicit ImpactExciter(uint64_t node_seed) : SegmentedNode(kParamCount), node_seed_(node_seed) {}

protected:
    void on_reset() noexcept override {
        active_ = false;
        pos_ = 0;
        lp_ = 0.0;
        rng_.reseed(node_seed_);
        bounces_left_ = 0;
        debris_left_ = 0;
    }

    void on_trigger(uint32_t /*port*/, uint64_t event_id) noexcept override {
        event_id_ = event_id;
        bounce_index_ = 0;
        bounces_left_ = static_cast<int>(param(kBounces));
        // Bouncing: each rebound has restitution x the previous velocity, so the
        // amplitude scales by e^k and the flight time (gap) shrinks by e each time.
        countdown_ = param(kBounceGapMs) * sample_rate() / 1000.0 * jitter(0x67617073ull /* gaps */, 0);
        schedule_debris();
        start_pulse(param(kEnergy), derive_seed(node_seed_, event_id), 1.0);
    }

    // 1 + jitter * u, u uniform in [-0.5, 0.5), from (event, stream, index).
    double jitter(uint64_t stream, int index) const noexcept {
        const double j = param(kBounceJitter);
        if (j <= 0.0) return 1.0;
        Random r(derive_seed(derive_seed(derive_seed(node_seed_, event_id_), stream), static_cast<uint64_t>(index)));
        return 1.0 + j * (r.next_unit() - 0.5);
    }

    void schedule_debris() noexcept {
        debris_left_ = std::clamp(static_cast<int>(param(kDebris)), 0, kMaxDebris);
        debris_next_ = 0;
        debris_clock_ = 0;
        if (debris_left_ == 0) return;
        Random r(derive_seed(derive_seed(node_seed_, event_id_), 0x646562726973ull /* debris */));
        const double span = param(kDebrisMs) * sample_rate() / 1000.0;
        for (int k = 0; k < debris_left_; ++k) {
            const double u = r.next_unit();
            debris_at_[static_cast<size_t>(k)] = static_cast<uint64_t>(1.0 + span * u * u);  // denser early
            debris_amp_[static_cast<size_t>(k)] = (0.25 + 0.75 * r.next_unit()) * (1.0 - 0.8 * u);
        }
        // Insertion sort keeps (time, amplitude) pairs together without allocating.
        for (int a = 1; a < debris_left_; ++a) {
            for (int b = a; b > 0 && debris_at_[static_cast<size_t>(b)] < debris_at_[static_cast<size_t>(b - 1)]; --b) {
                std::swap(debris_at_[static_cast<size_t>(b)], debris_at_[static_cast<size_t>(b - 1)]);
                std::swap(debris_amp_[static_cast<size_t>(b)], debris_amp_[static_cast<size_t>(b - 1)]);
            }
        }
    }

    void start_pulse(double energy, uint64_t seed, double contact_scale) noexcept {
        const double sr = sample_rate();
        length_ = std::max<uint32_t>(
            1, static_cast<uint32_t>(std::lround(param(kContactMs) * contact_scale * sr / 1000.0)));
        pos_ = 0;
        active_ = true;
        rng_.reseed(seed);
        pulse_amp_ = energy * kPi / (2.0 * static_cast<double>(length_));
        // Brightness: noise lowpass cutoff from 200 Hz to 0.45 * sr (exponential).
        const double max_fc = 0.45 * sr;
        const double fc = 200.0 * std::pow(max_fc / 200.0, param(kBrightness));
        lp_coef_ = 1.0 - std::exp(-kTwoPi * fc / sr);
        // 1/sqrt(N) keeps the noise burst's passband magnitude (~0.41) below the
        // unit-area pulse regardless of contact length; brightness only cuts highs.
        noise_amp_ = energy * param(kNoiseMix) / std::sqrt(static_cast<double>(length_));
        lp_ = 0.0;
    }

    void render(const NodeIO& io, uint32_t offset, uint32_t count) noexcept override {
        float* out = output_channel(io, 0, 0);
        if (out == nullptr) return;
        for (uint32_t i = 0; i < count; ++i) {
            if (bounces_left_ > 0) {
                countdown_ -= 1.0;
                if (countdown_ <= 0.0) {
                    const double e = param(kRestitution);
                    ++bounce_index_;
                    --bounces_left_;
                    // Hertzian contact: duration ~ velocity^(-1/5), velocity ~ e^k.
                    const double soften = std::pow(e, -0.2 * bounce_index_ * param(kBounceSoftening));
                    start_pulse(param(kEnergy) * std::pow(e, bounce_index_) * jitter(0x656e6572ull /* energy */, bounce_index_),
                                derive_seed(derive_seed(node_seed_, event_id_), static_cast<uint64_t>(bounce_index_)), soften);
                    countdown_ += std::max(1.0, param(kBounceGapMs) * sample_rate() / 1000.0 * std::pow(e, bounce_index_) *
                                                    jitter(0x67617073ull, bounce_index_));
                }
            }
            if (debris_next_ < debris_left_) {
                ++debris_clock_;
                while (debris_next_ < debris_left_ && debris_at_[static_cast<size_t>(debris_next_)] <= debris_clock_) {
                    // Small fragments: short, bright contacts.
                    start_pulse(param(kEnergy) * param(kDebrisEnergy) * debris_amp_[static_cast<size_t>(debris_next_)],
                                derive_seed(derive_seed(node_seed_, event_id_), 0x1000u + static_cast<uint64_t>(debris_next_)),
                                0.35);
                    ++debris_next_;
                }
            }
            double x = 0.0;
            if (active_) {
                const double env = std::sin(kPi * (static_cast<double>(pos_) + 0.5) / static_cast<double>(length_));
                lp_ += lp_coef_ * (static_cast<double>(rng_.next_bipolar()) - lp_);
                x = env * (pulse_amp_ + noise_amp_ * lp_);
                if (++pos_ >= length_) active_ = false;
            }
            out[offset + i] = static_cast<float>(x);
        }
    }

private:
    uint64_t node_seed_;
    Random rng_;
    bool active_ = false;
    uint32_t pos_ = 0;
    uint32_t length_ = 1;
    double pulse_amp_ = 0.0;
    double noise_amp_ = 0.0;
    double lp_ = 0.0;
    double lp_coef_ = 1.0;
    uint64_t event_id_ = 0;
    int bounce_index_ = 0;
    int bounces_left_ = 0;
    double countdown_ = 0.0;
    std::array<uint64_t, kMaxDebris> debris_at_{};
    std::array<double, kMaxDebris> debris_amp_{};
    int debris_left_ = 0, debris_next_ = 0;
    uint64_t debris_clock_ = 0;
};

}  // namespace

NodeDescriptor make_impact_exciter_descriptor() {
    NodeDescriptor d;
    d.type = "sf.excitation.impact";
    d.node_version = 1;
    d.label = "Impact Exciter";
    d.category = "excitation";
    d.description = "Trigger-driven contact pulse + noise burst; feed into a resonator.";
    d.ports = {event_in("trigger", "Starts one impact"), audio_out("audio_out", 1, "Excitation signal (mono)")};
    d.parameters = {
        float_param("contact_ms", "Contact time", "ms", 8.0, 0.1, 50.0, "log", 0.0, UpdateRate::Block,
                    "Contact duration; longer = softer/darker. Read at trigger time."),
        float_param("energy", "Energy", "normalized", 0.7, 0.0, 1.0, "linear", 0.0, UpdateRate::Block,
                    "Impact strength. Read at trigger time."),
        float_param("brightness", "Brightness", "normalized", 0.5, 0.0, 1.0, "linear", 0.0, UpdateRate::Block,
                    "Spectral tilt of the contact noise."),
        float_param("noise_mix", "Contact noise", "normalized", 0.3, 0.0, 1.0, "linear", 0.0, UpdateRate::Block,
                    "Amount of contact noise relative to the pulse."),
        int_param("bounces", "Bounces", "count", 0, 0, 8, false,
                  "Extra rebound hits after each trigger (set-down / drop sounds)."),
        float_param("bounce_gap_ms", "First bounce gap", "ms", 60.0, 5.0, 400.0, "log", 0.0, UpdateRate::Block,
                    "Time to the first rebound; later gaps shrink by the restitution."),
        float_param("restitution", "Bounciness", "ratio", 0.45, 0.05, 0.95, "linear", 0.0, UpdateRate::Block,
                    "Velocity kept per rebound: amplitude x e^k, gap x e^k."),
        float_param("bounce_softening", "Bounce softening", "normalized", 0.0, 0.0, 1.0, "linear", 0.0, UpdateRate::Block,
                    "1 = Hertzian contact: lighter rebounds have longer, darker contacts (t ~ v^-1/5)."),
        float_param("bounce_jitter", "Bounce randomness", "normalized", 0.0, 0.0, 1.0, "linear", 0.0, UpdateRate::Block,
                    "Seeded random variation of each rebound's gap and strength (±50% at 1)."),
        int_param("debris", "Fragments", "count", 0, 0, kMaxDebris, false,
                  "Small seeded random contacts after the hit (breaking, rattling, settling)."),
        float_param("debris_ms", "Fragment duration", "ms", 300.0, 10.0, 3000.0, "log", 0.0, UpdateRate::Block,
                    "Time span of the debris shower (denser early)."),
        float_param("debris_energy", "Fragment energy", "ratio", 0.2, 0.0, 1.0, "linear", 0.0, UpdateRate::Block,
                    "Fragment strength relative to the main hit."),
    };
    d.factory = [](const NodeCreateContext& ctx) { return std::make_unique<ImpactExciter>(ctx.node_seed); };
    return d;
}

}  // namespace sonoforge::dsp
