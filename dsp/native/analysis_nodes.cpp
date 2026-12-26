// Nodes for analysis / resynthesis of recorded objects:
//
//   sf.resonator.modes   — explicit mode table (up to 24 modes): each mode has its
//                          own frequency, T60 and level, measured from a recording
//                          (python/optimization/analyze_modes.py). Global pitch /
//                          decay scales and a spectral tilt keep it editable.
//                          Modes start with seeded random polarity (the product
//                          of the mode shapes at the strike and listening
//                          points), so they do not add up to an unphysical
//                          spike. `bloom` models the energy transfer of gongs
//                          and cymbals: upper modes swell after the strike.
//                          `beat_hz` splits every mode into a doublet (bells
//                          and other near-symmetric objects), so its envelope
//                          beats as in a real bell.
//   sf.filter.noise_bank — excitation-driven noise texture in 9 octave bands
//                          (63 Hz .. 16 kHz). Every input pulse injects energy into
//                          each band envelope, which then decays with the band's
//                          own T60, so bounces automatically get matching noise.
//
// Both are sample-accurate and block-size independent.

#include <algorithm>
#include <array>
#include <cmath>
#include <string>

#include "native_nodes.hpp"
#include "node_base.hpp"
#include "sonoforge/random.hpp"

namespace sonoforge::dsp {
namespace {

constexpr int kTableModes = 24;
constexpr int kBands = 9;
constexpr std::array<double, kBands> kBandHz = {63, 125, 250, 500, 1000, 2000, 4000, 8000, 16000};

// =====================================================================
// sf.resonator.modes
// =====================================================================
class ModeTable final : public SegmentedNode {
public:
    // Global params first, then (hz, t60, db) per mode.
    enum Global : uint32_t { kCount, kPitch, kDecay, kTilt, kGainDb, kGlideCents, kGlideMs, kPolarity, kBloom, kBloomMs,
                          kBeatHz, kBeatDepth, kGlobalCount };
    static constexpr uint32_t kParamCount = kGlobalCount + 3 * kTableModes;
    static uint32_t hz(int k) { return kGlobalCount + 3 * static_cast<uint32_t>(k); }
    static uint32_t t60(int k) { return hz(k) + 1; }
    static uint32_t db(int k) { return hz(k) + 2; }

    ModeTable() : SegmentedNode(kParamCount) {}

protected:
    void on_reset() noexcept override {
        for (auto& m : modes_) m.y1 = m.y2 = m.ty1 = m.ty2 = 0.0;
        since_ = kIdle;
        dirty_ = true;
    }
    void on_parameter(uint32_t, double) noexcept override { dirty_ = true; }

    void render(const NodeIO& io, uint32_t offset, uint32_t count) noexcept override {
        if (dirty_) update();
        const float* in = input_channel(io, 0, 0);
        float* out = output_channel(io, 0, 0);
        if (out == nullptr) return;
        const bool gliding = std::fabs(param(kGlideCents)) > 1e-6;
        const bool blooming = param(kBloom) > 1e-6;
        for (uint32_t i = 0; i < count; ++i) {
            const double x = in != nullptr ? static_cast<double>(in[offset + i]) : 0.0;
            // Pitch glide / bloom: both evolve after each excitation; the
            // coefficients follow every 32 samples counted from the excitation.
            if (gliding || blooming) {
                if (x != 0.0) since_ = 0;
                if (since_ % 32 == 0) {
                    if (gliding && since_ < glide_end_) set_frequencies(glide_factor(since_));
                    if (blooming && since_ < bloom_end_) set_bloom(since_);
                }
                if (since_ < kIdle) ++since_;
            }
            double sum = 0.0;
            for (int k = 0; k < active_; ++k) {
                Mode& m = modes_[static_cast<size_t>(k)];
                if (!m.on) continue;
                double y = m.a1 * m.y1 + m.a2 * m.y2 + m.b * x;
                m.y2 = m.y1;
                m.y1 = y;
                if (beating_) {   // doublet partner, slightly higher
                    const double t = m.ta1 * m.ty1 + m.a2 * m.ty2 + m.tb * x;
                    m.ty2 = m.ty1;
                    m.ty1 = t;
                    y += t;
                }
                sum += y * m.out_gain;
            }
            out[offset + i] = static_cast<float>(sum * gain_);
        }
        for (auto& m : modes_) {
            if (std::fabs(m.y1) < 1e-25 && std::fabs(m.y2) < 1e-25) m.y1 = m.y2 = 0.0;
            if (std::fabs(m.ty1) < 1e-25 && std::fabs(m.ty2) < 1e-25) m.ty1 = m.ty2 = 0.0;
        }
    }

private:
    struct Mode {
        bool on = false;
        double a1 = 0, a2 = 0, b = 0, y1 = 0, y2 = 0;
        double f = 0, r = 0, amp = 0;
        double out_gain = 1.0, bloom_weight = 0.0;
        double ta1 = 0, tb = 0, ty1 = 0, ty2 = 0, beat = 0, split = 1.0;   // doublet partner
    };
    static constexpr uint64_t kIdle = ~uint64_t{0} >> 1;

    double glide_factor(uint64_t samples) const noexcept {
        const double tau = param(kGlideMs) / 1000.0 * sample_rate();
        return std::pow(2.0, param(kGlideCents) / 1200.0 * std::exp(-static_cast<double>(samples) / tau));
    }

    void set_frequencies(double factor) noexcept {
        const double sr = sample_rate();
        for (int k = 0; k < active_; ++k) {
            Mode& m = modes_[static_cast<size_t>(k)];
            if (!m.on) continue;
            const double w = kTwoPi * std::min(m.f * factor, 0.49 * sr) / sr;
            m.a1 = 2.0 * m.r * std::cos(w);
            m.b = std::sin(w) * m.amp * m.split;
            if (beating_) {
                const double wt = kTwoPi * std::min(m.f * factor + m.beat, 0.49 * sr) / sr;
                m.ta1 = 2.0 * m.r * std::cos(wt);
                m.tb = std::sin(wt) * m.amp * (1.0 - m.split);
            }
        }
    }

    // Upper modes start at (1 - bloom * weight) and swell to full level.
    void set_bloom(uint64_t samples) noexcept {
        const double tau = param(kBloomMs) / 1000.0 * sample_rate();
        const double fall = param(kBloom) * std::exp(-static_cast<double>(samples) / tau);
        for (int k = 0; k < active_; ++k) {
            Mode& m = modes_[static_cast<size_t>(k)];
            m.out_gain = 1.0 - fall * m.bloom_weight;
        }
    }

    void update() noexcept {
        dirty_ = false;
        const double sr = sample_rate();
        active_ = std::clamp(static_cast<int>(param(kCount)), 1, kTableModes);
        const double pitch = param(kPitch), decay = param(kDecay), tilt = param(kTilt);
        const auto polarity_seed = static_cast<uint64_t>(param(kPolarity));
        const double beat_hz = param(kBeatHz);
        beating_ = beat_hz > 1e-6 && param(kBeatDepth) > 1e-6;
        double lowest = 1e9;
        for (int k = 0; k < active_; ++k) lowest = std::min(lowest, param(hz(k)) * pitch);
        for (int k = 0; k < kTableModes; ++k) {
            Mode& m = modes_[static_cast<size_t>(k)];
            const double f = param(hz(k)) * pitch;
            if (k >= active_ || f >= 0.49 * sr) {
                m.on = false;
                m.y1 = m.y2 = m.ty1 = m.ty2 = 0.0;
                continue;
            }
            const double t = std::max(0.002, param(t60(k)) * decay);
            const double r = std::exp(-6.907755278982137 / (t * sr));
            const double w = kTwoPi * f / sr;
            // Tilt in dB per octave relative to 1 kHz.
            const double level_db = param(db(k)) + tilt * std::log2(f / 1000.0);
            m.on = true;
            m.f = f;
            m.r = r;
            double sign = 1.0;
            if (polarity_seed != 0 && k > 0) {
                Random rng(derive_seed(polarity_seed, static_cast<uint64_t>(k)));
                sign = rng.next_unit() < 0.5 ? -1.0 : 1.0;
            }
            m.amp = sign * std::pow(10.0, level_db / 20.0);
            // Doublet: partner beat_hz * (0.5 .. 1.5) higher (seeded per mode);
            // depth 1 = equal halves (full beating), 0 = single mode.
            Random beat_rng(derive_seed(polarity_seed + 0x62656174ull /* beat */, static_cast<uint64_t>(k)));
            m.beat = beat_hz * (0.5 + beat_rng.next_unit());
            m.split = beating_ ? 1.0 - 0.5 * param(kBeatDepth) : 1.0;
            if (!beating_) m.ty1 = m.ty2 = 0.0;
            m.bloom_weight = std::clamp(std::log2(f / lowest) / 4.0, 0.0, 1.0);  // full swell 4 octaves up
            m.out_gain = 1.0;
            m.a1 = 2.0 * r * std::cos(w);
            m.a2 = -r * r;
            m.b = std::sin(w) * m.amp * m.split;
            const double wt = kTwoPi * std::min(f + m.beat, 0.49 * sr) / sr;
            m.ta1 = 2.0 * r * std::cos(wt);
            m.tb = beating_ ? std::sin(wt) * m.amp * (1.0 - m.split) : 0.0;
        }
        gain_ = std::pow(10.0, param(kGainDb) / 20.0);
        glide_end_ = static_cast<uint64_t>(8.0 * param(kGlideMs) / 1000.0 * sr) + 32;
        bloom_end_ = static_cast<uint64_t>(8.0 * param(kBloomMs) / 1000.0 * sr) + 32;
        if (std::fabs(param(kGlideCents)) > 1e-6 && since_ < glide_end_) set_frequencies(glide_factor(since_));
        if (param(kBloom) > 1e-6 && since_ < bloom_end_) set_bloom(since_);
    }
    std::array<Mode, kTableModes> modes_{};
    int active_ = 0;
    double gain_ = 1.0;
    bool dirty_ = true;
    uint64_t since_ = kIdle;
    uint64_t bloom_end_ = 0;
    bool beating_ = false;
    uint64_t glide_end_ = 0;
};

// =====================================================================
// sf.filter.noise_bank
// =====================================================================
class NoiseBank final : public SegmentedNode {
public:
    enum Global : uint32_t { kLevelDb, kDecayScale, kGlobalCount };
    static constexpr uint32_t kParamCount = kGlobalCount + 2 * kBands;
    static uint32_t band_db(int k) { return kGlobalCount + 2 * static_cast<uint32_t>(k); }
    static uint32_t band_ms(int k) { return band_db(k) + 1; }

    explicit NoiseBank(uint64_t seed) : SegmentedNode(kParamCount), seed_(seed) {}

protected:
    void on_reset() noexcept override {
        rng_.reseed(seed_);
        for (auto& b : bands_) b = Band{};
        update();
    }
    void on_parameter(uint32_t, double) noexcept override { update(); }

    void render(const NodeIO& io, uint32_t offset, uint32_t count) noexcept override {
        const float* in = input_channel(io, 0, 0);
        float* out = output_channel(io, 0, 0);
        if (out == nullptr) return;
        for (uint32_t i = 0; i < count; ++i) {
            // Unit-area excitation pulses inject their area into every band envelope.
            const double inject = in != nullptr ? std::fabs(static_cast<double>(in[offset + i])) : 0.0;
            const double n = static_cast<double>(rng_.next_bipolar());
            double y = 0.0;
            for (auto& b : bands_) {
                if (!b.on) continue;
                b.env = b.env * b.decay + inject;
                if (b.env < 1e-9) {
                    b.env = 0.0;
                    continue;
                }
                const double v3 = n - b.ic2;
                const double v1 = b.a1 * b.ic1 + b.a2 * v3;
                const double v2 = b.ic2 + b.a2 * b.ic1 + b.a3 * v3;
                b.ic1 = 2.0 * v1 - b.ic1;
                b.ic2 = 2.0 * v2 - b.ic2;
                y += b.gain * b.env * v1;
            }
            out[offset + i] = static_cast<float>(y * level_);
        }
        for (auto& b : bands_) {
            if (std::fabs(b.ic1) < 1e-25) b.ic1 = 0.0;
            if (std::fabs(b.ic2) < 1e-25) b.ic2 = 0.0;
        }
    }

private:
    struct Band {
        bool on = false;
        double env = 0, decay = 0, gain = 0;
        double ic1 = 0, ic2 = 0, a1 = 0, a2 = 0, a3 = 0;
    };
    void update() noexcept {
        const double sr = sample_rate();
        const double q = 1.41;  // ~1 octave
        for (int k = 0; k < kBands; ++k) {
            Band& b = bands_[static_cast<size_t>(k)];
            const double fc = kBandHz[static_cast<size_t>(k)];
            b.on = fc < 0.45 * sr && param(band_db(k)) > -79.0;
            const double g = std::tan(kPi * std::min(fc, 0.45 * sr) / sr);
            const double kk = 1.0 / q;
            b.a1 = 1.0 / (1.0 + g * (g + kk));
            b.a2 = g * b.a1;
            b.a3 = g * b.a2;
            // k * band = unity peak gain; white noise (rms 0.577) through it has rms
            // ~0.577 * sqrt(pi fc / (q sr)): normalise so env = 1 gives rms = 1.
            const double norm = kk / (0.577 * std::sqrt(kPi * std::min(fc, 0.45 * sr) / (q * sr)));
            b.gain = norm * std::pow(10.0, param(band_db(k)) / 20.0);
            const double t60 = std::max(0.5, param(band_ms(k)) * param(kDecayScale)) / 1000.0;
            b.decay = std::exp(-6.907755278982137 / (t60 * sr));
        }
        level_ = std::pow(10.0, param(kLevelDb) / 20.0);
    }
    uint64_t seed_;
    Random rng_;
    std::array<Band, kBands> bands_{};
    double level_ = 1.0;
};

}  // namespace

NodeDescriptor make_mode_table_descriptor() {
    NodeDescriptor d;
    d.type = "sf.resonator.modes";
    d.node_version = 1;
    d.label = "Mode Table";
    d.category = "resonator";
    d.description = "Explicit table of up to 24 modes (frequency, T60, level), e.g. measured from a recording.";
    d.ports = {audio_in("excitation_in", 1), audio_out("audio_out", 1)};
    d.parameters = {
        int_param("mode_count", "Modes", "count", 8, 1, kTableModes, false),
        float_param("pitch_scale", "Pitch scale", "ratio", 1.0, 0.25, 4.0, "log", 0.0, UpdateRate::Block,
                    "Multiplies every mode frequency (object size)."),
        float_param("decay_scale", "Decay scale", "ratio", 1.0, 0.1, 10.0, "log", 0.0, UpdateRate::Block,
                    "Multiplies every mode T60 (damping)."),
        float_param("tilt_db_oct", "Spectral tilt", "dB/oct", 0.0, -12.0, 12.0, "linear", 0.0, UpdateRate::Block,
                    "Level change per octave relative to 1 kHz (brightness)."),
        float_param("gain_db", "Gain", "dB", 0.0, -60.0, 40.0, "linear", 0.0, UpdateRate::Block),
        float_param("glide_cents", "Pitch glide", "cents", 0.0, -1200.0, 1200.0, "linear", 0.0, UpdateRate::Block,
                    "Pitch offset right after each excitation, settling to the mode frequency (gongs, thin plates)."),
        float_param("glide_ms", "Glide time", "ms", 150.0, 5.0, 3000.0, "log", 0.0, UpdateRate::Block,
                    "Time constant of the glide."),
        int_param("polarity_seed", "Mode polarity", "seed", 1, 0, 999, false,
                  "Seeded random sign per mode (0 = all in phase, which adds up to a click)."),
        float_param("bloom", "Energy transfer", "normalized", 0.0, 0.0, 1.0, "linear", 0.0, UpdateRate::Block,
                    "Upper modes start quieter and swell after each strike (gongs, cymbals)."),
        float_param("bloom_ms", "Transfer time", "ms", 300.0, 5.0, 5000.0, "log", 0.0, UpdateRate::Block,
                    "Time constant of the swell."),
        float_param("beat_hz", "Beat rate", "Hz", 0.0, 0.0, 20.0, "linear", 0.0, UpdateRate::Block,
                    "Splits each mode into a doublet beat_hz x (0.5..1.5) apart: the slow beating of bells."),
        float_param("beat_depth", "Beat depth", "normalized", 1.0, 0.0, 1.0, "linear", 0.0, UpdateRate::Block,
                    "1 = equal doublet halves (full beating)."),
    };
    for (int k = 0; k < kTableModes; ++k) {
        const std::string n = std::to_string(k + 1);
        d.parameters.push_back(float_param("mode" + n + "_hz", "Mode " + n + " frequency", "Hz", 440.0 * (k + 1), 20.0, 20000.0,
                                           "log", 0.0, UpdateRate::Block));
        d.parameters.push_back(float_param("mode" + n + "_t60", "Mode " + n + " T60", "s", 0.5, 0.002, 30.0, "log", 0.0,
                                           UpdateRate::Block));
        d.parameters.push_back(float_param("mode" + n + "_db", "Mode " + n + " level", "dB", std::max(-80.0, -3.0 * k), -80.0, 20.0, "linear",
                                           0.0, UpdateRate::Block));
    }
    d.factory = [](const NodeCreateContext&) { return std::make_unique<ModeTable>(); };
    return d;
}

NodeDescriptor make_noise_bank_descriptor() {
    NodeDescriptor d;
    d.type = "sf.filter.noise_bank";
    d.node_version = 1;
    d.label = "Noise Bank";
    d.category = "filter";
    d.description = "Excitation-driven noise in 9 octave bands (63 Hz-16 kHz), each with its own level and T60.";
    d.ports = {audio_in("audio_in", 1, false, "Excitation pulses (e.g. impact output)"), audio_out("audio_out", 1)};
    d.parameters = {
        float_param("level_db", "Overall level", "dB", 0.0, -60.0, 40.0, "linear", 0.0, UpdateRate::Block),
        float_param("decay_scale", "Decay scale", "ratio", 1.0, 0.1, 10.0, "log", 0.0, UpdateRate::Block),
    };
    static const char* names[kBands] = {"63", "125", "250", "500", "1k", "2k", "4k", "8k", "16k"};
    for (int k = 0; k < kBands; ++k) {
        const std::string n = names[k];
        d.parameters.push_back(float_param("band" + n + "_db", n + " Hz level", "dB", -80.0, -80.0, 20.0, "linear", 0.0,
                                           UpdateRate::Block, "-80 = band off"));
        d.parameters.push_back(float_param("band" + n + "_ms", n + " Hz T60", "ms", 40.0, 1.0, 5000.0, "log", 0.0,
                                           UpdateRate::Block));
    }
    d.factory = [](const NodeCreateContext& ctx) { return std::make_unique<NoiseBank>(ctx.node_seed); };
    return d;
}

}  // namespace sonoforge::dsp
