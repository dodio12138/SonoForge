// sf.resonator.modal — bank of two-pole resonators.
//
//   h(t) = sum_k A_k * exp(-t / tau_k) * sin(2*pi*f_k*t)
//
// Each mode is y[n] = 2 r cos(w) y[n-1] - r^2 y[n-2] + A_k sin(w) x[n], whose
// impulse response is A_k r^n sin(w (n + 1)), i.e. unit amplitude per unit
// impulse. Mode amplitudes are normalised so that sum A_k = 1.
// `decay_s` is the T60 (time to -60 dB) of the fundamental.

#include <algorithm>
#include <array>
#include <cmath>

#include "native_nodes.hpp"
#include "node_base.hpp"
#include "sonoforge/random.hpp"

namespace sonoforge::dsp {

namespace {

// Approximate ratios of a circular membrane (Bessel zeros j_mn / j_01).
constexpr std::array<double, kMaxModes> kMembraneRatios = {
    1.0000, 1.5933, 2.1355, 2.2954, 2.6531, 2.9173, 3.1555, 3.5001, 3.5985, 3.6475, 4.0589,
    4.1317, 4.2304, 4.6010, 4.6101, 4.8319, 4.9033, 5.0836, 5.1308, 5.4121, 5.5404, 5.5531,
    5.6508, 5.9765, 6.0194, 6.1526, 6.1631, 6.2087, 6.4827, 6.5286, 6.6690, 6.7462};

// Bell-like partials relative to the hum (hum 1, prime 2, tierce 2.4, quint 3,
// nominal 4, ...); approximate, for small bells and chimes.
constexpr std::array<double, kMaxModes> kBellRatios = {
    1.0,  2.0,  2.4,  3.0,  4.0,  5.04, 5.33, 6.0,  6.67, 8.0,  8.8,  9.6,  10.7, 12.0, 13.4, 14.4,
    16.0, 17.6, 19.2, 21.0, 22.6, 24.0, 26.0, 28.0, 30.5, 32.0, 34.5, 37.0, 40.0, 42.6, 45.0, 48.0};

// Free-free beam: beta_n L = 4.7300, 7.8532, 10.9956, 14.1372, ~(2n+1)pi/2.
double bar_beta(int k) noexcept {
    static constexpr double kFirst[] = {4.730040745, 7.853204624, 10.99560784, 14.13716549};
    if (k < 4) return kFirst[k];
    return (2.0 * (k + 1) + 1.0) * kPi / 2.0;
}

}  // namespace

double modal_base_ratio(ModeModel model, int k) noexcept {
    switch (model) {
        case ModeModel::Harmonic: return static_cast<double>(k + 1);
        case ModeModel::Bar: {
            const double r = bar_beta(k) / bar_beta(0);
            return r * r;
        }
        case ModeModel::Membrane: return kMembraneRatios[static_cast<size_t>(k)];
        case ModeModel::Bell: return kBellRatios[static_cast<size_t>(k)];
    }
    return static_cast<double>(k + 1);
}

namespace physics {

// Free-free Euler-Bernoulli beam, mode k at x in [0, 1], integral of phi^2 = 1:
//   phi = cosh bx + cos bx - s (sinh bx + sin bx),
//   s = (cosh b - cos b) / (sinh b - sin b).
// Written with e^-bx and (1 - s) e^bx, which stay accurate for large b; |phi|
// is symmetric about the middle, even-numbered modes with the same sign.
double bar_shape(int k, double x) noexcept {
    x = std::clamp(x, 0.0, 1.0);
    const double flip = x > 0.5 && k % 2 == 1 ? -1.0 : 1.0;
    if (x > 0.5) x = 1.0 - x;
    const double b = bar_beta(k);
    const double den = std::sinh(b) - std::sin(b);
    const double one_minus_s = (std::cos(b) - std::sin(b) - std::exp(-b)) / den;
    const double s = 1.0 - one_minus_s;
    return flip * (0.5 * (1.0 + s) * std::exp(-b * x) + 0.5 * one_minus_s * std::exp(b * x) + std::cos(b * x) -
                   s * std::sin(b * x));
}

namespace {

// Number of nodal diameters m of each entry of kMembraneRatios.
constexpr std::array<int, kMaxModes> kMembraneDiameters = {0, 1, 2, 0, 3, 1, 4, 2, 0, 5, 3, 6, 1, 4, 7, 2,
                                                           0, 8, 5, 3, 1, 9, 6, 4, 10, 2, 7, 0, 11, 5, 8, 3};

// J_m(x) = 1/pi * integral_0^pi cos(m t - x sin t) dt; the trapezoid rule is
// exact up to J_(48-m)(x), negligible for x < 17, m < 13.
double bessel_j(int m, double x) noexcept {
    constexpr int kSteps = 24;
    double sum = 0.5 * (1.0 + (m % 2 == 0 ? 1.0 : -1.0));
    for (int i = 1; i < kSteps; ++i) {
        const double t = kPi * i / kSteps;
        sum += std::cos(m * t - x * std::sin(t));
    }
    return sum / kSteps;
}

// 1 / rms of J_m(j r) cos(m theta) over the disc.
const std::array<double, kMaxModes> kMembraneNorm = [] {
    std::array<double, kMaxModes> n{};
    for (size_t k = 0; k < n.size(); ++k) {
        const int m = kMembraneDiameters[k];
        n[k] = (m == 0 ? 1.0 : std::sqrt(2.0)) / std::fabs(bessel_j(m + 1, 2.404825558 * kMembraneRatios[k]));
    }
    return n;
}();

}  // namespace

// Clamped circular membrane, mode k at radius r (0..1) and angle theta, rms 1.
double membrane_shape(int k, double r, double theta) noexcept {
    const size_t i = static_cast<size_t>(std::clamp(k, 0, kMaxModes - 1));
    const int m = kMembraneDiameters[i];
    return kMembraneNorm[i] * bessel_j(m, 2.404825558 * kMembraneRatios[i] * std::clamp(r, 0.0, 1.0)) * std::cos(m * theta);
}

}  // namespace physics

double modal_ratio(ModeModel model, int k, double inharmonicity) noexcept {
    // Exponent stretch keeps the fundamental fixed and spreads upper partials.
    return std::pow(modal_base_ratio(model, k), 1.0 + 0.25 * inharmonicity);
}

namespace {

enum Param : uint32_t {
    kFundamental,
    kDecay,
    kModeCount,
    kModeModel,
    kInharmonicity,
    kHighDamping,
    kRolloff,
    kDetuneCents,
    kWet,
    kPolarity,
    kParamCount
};

class ModalResonator final : public SegmentedNode {
public:
    explicit ModalResonator(uint64_t node_seed) : SegmentedNode(kParamCount), node_seed_(node_seed) {}

protected:
    bool on_prepare() override {
        wet_.configure(sample_rate(), 10.0);
        return true;
    }

    void on_reset() noexcept override {
        for (auto& m : modes_) m.y1 = m.y2 = 0.0;
        wet_.reset(param(kWet));
        // Per-mode random detune derived from the node seed (stable per seed).
        Random rng(derive_seed(node_seed_, 0x6d6f646573ull /* "modes" */));
        for (auto& r : detune_random_) r = static_cast<double>(rng.next_bipolar());
        dirty_ = true;
    }

    void on_parameter(uint32_t index, double value) noexcept override {
        if (index == kWet) wet_.set_target(value);
        else dirty_ = true;
    }

    void render(const NodeIO& io, uint32_t offset, uint32_t count) noexcept override {
        if (dirty_) update_coefficients();
        const float* in = input_channel(io, 0, 0);
        float* out = output_channel(io, 0, 0);
        if (out == nullptr) return;
        for (uint32_t i = 0; i < count; ++i) {
            const double x = in != nullptr ? static_cast<double>(in[offset + i]) : 0.0;
            double sum = 0.0;
            for (int k = 0; k < active_modes_; ++k) {
                Mode& m = modes_[static_cast<size_t>(k)];
                const double y = m.a1 * m.y1 + m.a2 * m.y2 + m.b * x;
                m.y2 = m.y1;
                m.y1 = y;
                sum += y;
            }
            const double wet = wet_.next();
            out[offset + i] = static_cast<float>(wet * sum + (1.0 - wet) * x);
        }
        // Flush denormals once the resonators have decayed.
        for (int k = 0; k < active_modes_; ++k) {
            Mode& m = modes_[static_cast<size_t>(k)];
            if (std::fabs(m.y1) < 1e-25 && std::fabs(m.y2) < 1e-25) m.y1 = m.y2 = 0.0;
        }
    }

private:
    struct Mode {
        double a1 = 0.0, a2 = 0.0, b = 0.0;
        double y1 = 0.0, y2 = 0.0;
    };

    void update_coefficients() noexcept {
        dirty_ = false;
        const double sr = sample_rate();
        const double nyquist_limit = 0.49 * sr;
        const auto model = static_cast<ModeModel>(static_cast<int>(param(kModeModel)));
        const int count = std::clamp(static_cast<int>(param(kModeCount)), 0, kMaxModes);   // 0 = no modal sound
        const double f0 = param(kFundamental);
        const double t60 = param(kDecay);
        const double inharm = param(kInharmonicity);
        const double high_damping = param(kHighDamping);
        const double rolloff = param(kRolloff);
        const double detune = param(kDetuneCents);

        std::array<double, kMaxModes> amp{};
        double amp_sum = 0.0;
        int active = 0;
        for (int k = 0; k < count; ++k) {
            const double ratio = modal_ratio(model, k, inharm);
            const double cents = detune * detune_random_[static_cast<size_t>(k)];
            const double f = f0 * ratio * std::pow(2.0, cents / 1200.0);
            if (f >= nyquist_limit) break;  // ratios increase monotonically
            const double t60_k = std::max(0.001, t60 / std::pow(ratio, 1.5 * high_damping));
            const double r = std::exp(-6.907755278982137 / (t60_k * sr));  // ln(1000)
            const double w = kTwoPi * f / sr;
            Mode& m = modes_[static_cast<size_t>(k)];
            m.a1 = 2.0 * r * std::cos(w);
            m.a2 = -r * r;
            m.b = std::sin(w);
            amp[static_cast<size_t>(k)] = 1.0 / std::pow(static_cast<double>(k + 1), rolloff);
            amp_sum += amp[static_cast<size_t>(k)];
            ++active;
        }
        // Polarity: the sign of each mode at the strike/listening points. All
        // positive (seed 0) adds every mode up into a click at the onset.
        const auto polarity_seed = static_cast<uint64_t>(param(kPolarity));
        for (int k = 0; k < active; ++k) {
            double sign = 1.0;
            if (polarity_seed != 0 && k > 0) {
                Random rng(derive_seed(polarity_seed, static_cast<uint64_t>(k)));
                sign = rng.next_unit() < 0.5 ? -1.0 : 1.0;
            }
            modes_[static_cast<size_t>(k)].b *= sign * amp[static_cast<size_t>(k)] / amp_sum;
        }
        // Silence modes that became inactive (e.g. fundamental raised).
        for (int k = active; k < active_modes_; ++k) {
            modes_[static_cast<size_t>(k)].y1 = modes_[static_cast<size_t>(k)].y2 = 0.0;
        }
        active_modes_ = active;
    }

    uint64_t node_seed_;
    std::array<Mode, kMaxModes> modes_{};
    std::array<double, kMaxModes> detune_random_{};
    int active_modes_ = 0;
    bool dirty_ = true;
    LinearSmoother wet_;
};

void validate_modal(const NodeDescriptor& d, const ResolvedParameterValues& p, const NodeValidationContext& ctx,
                    Diagnostics& diags) {
    (void)d;
    const double limit = 0.49 * ctx.sample_rate;
    const double f0 = p[kFundamental];
    if (f0 >= limit) {
        diags.error("E_NYQUIST", "fundamental_hz must be below 0.49 * sample_rate (" + std::to_string(limit) + " Hz)",
                    ctx.field_path + ".parameters.fundamental_hz", ctx.node_id);
        return;
    }
    const auto model = static_cast<ModeModel>(static_cast<int>(p[kModeModel]));
    const int count = static_cast<int>(p[kModeCount]);
    int disabled = 0;
    for (int k = 0; k < count; ++k) {
        if (f0 * modal_ratio(model, k, p[kInharmonicity]) >= limit) ++disabled;
    }
    if (disabled > 0) {
        diags.warning("W_MODES_ABOVE_NYQUIST",
                      std::to_string(disabled) + " of " + std::to_string(count) +
                          " modes exceed 0.49 * sample_rate and are disabled",
                      ctx.field_path + ".parameters.mode_count", ctx.node_id);
    }
}

}  // namespace

NodeDescriptor make_modal_resonator_descriptor() {
    NodeDescriptor d;
    d.type = "sf.resonator.modal";
    d.node_version = 1;
    d.label = "Modal Resonator";
    d.category = "resonator";
    d.description = "Bank of exponentially decaying sinusoidal modes driven by an excitation signal.";
    d.ports = {audio_in("excitation_in", 1, false, "Excitation (mono)"), audio_out("audio_out", 1)};
    d.parameters = {
        float_param("fundamental_hz", "Fundamental", "Hz", 420.0, 20.0, 12000.0, "log", 0.0, UpdateRate::Block,
                    "Frequency of the first mode."),
        float_param("decay_s", "Decay (T60)", "s", 0.75, 0.005, 30.0, "log", 0.0, UpdateRate::Block,
                    "Time for the fundamental to decay by 60 dB."),
        int_param("mode_count", "Modes", "count", 8, 0, kMaxModes, true, "Number of modes (static); 0 = no modal sound."),
        enum_param("mode_model", "Mode model", {"harmonic", "bar", "membrane", "bell"}, 1, false,
                   "Mode frequency ratio model: harmonic string, free-free bar, circular membrane, bell."),
        float_param("inharmonicity", "Inharmonicity", "normalized", 0.0, 0.0, 1.0, "linear", 0.0, UpdateRate::Block,
                    "Stretches upper mode ratios (ratio^(1 + 0.25 x))."),
        float_param("high_damping", "High damping", "normalized", 0.5, 0.0, 1.0, "linear", 0.0, UpdateRate::Block,
                    "Higher modes decay faster: T60_k = decay_s / ratio^(1.5 x)."),
        float_param("mode_rolloff", "Mode roll-off", "ratio", 0.5, 0.0, 3.0, "linear", 0.0, UpdateRate::Block,
                    "Mode amplitude A_k ~ 1 / k^rolloff."),
        float_param("detune_cents", "Random detune", "cents", 0.0, 0.0, 50.0, "linear", 0.0, UpdateRate::Block,
                    "Seeded random per-mode detune; different project seeds give variants."),
        float_param("wet", "Wet", "normalized", 1.0, 0.0, 1.0, "linear", 10.0, UpdateRate::Sample,
                    "Mix between resonator output and the dry excitation."),
        int_param("polarity_seed", "Mode polarity", "seed", 0, 0, 999, false,
                  "Seeded random sign per mode (0 = all in phase: a click at the onset)."),
    };
    d.factory = [](const NodeCreateContext& ctx) { return std::make_unique<ModalResonator>(ctx.node_seed); };
    d.validate = validate_modal;
    return d;
}

}  // namespace sonoforge::dsp
