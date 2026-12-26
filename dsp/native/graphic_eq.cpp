// sf.filter.graphic_eq — 10-band octave graphic equaliser (31.5 Hz .. 16 kHz).
//
// Cascade of RBJ peaking biquads (one octave wide, Q = sqrt(2)) plus an output
// gain. Used to reproduce the colouration that the microphone, its distance
// and the room add to a recording (python/optimization matches the long-term
// spectrum with it), or simply as a tone control. Coefficients are recomputed
// when a band changes; static parameters, no allocation.

#include <array>
#include <cmath>
#include <string>
#include <vector>

#include "native_nodes.hpp"
#include "node_base.hpp"

namespace sonoforge::dsp {
namespace {

constexpr int kEqBands = 10;
constexpr std::array<double, kEqBands> kEqHz = {31.5, 63, 125, 250, 500, 1000, 2000, 4000, 8000, 16000};
constexpr std::array<const char*, kEqBands> kEqNames = {"31", "63", "125", "250", "500", "1k", "2k", "4k", "8k", "16k"};
constexpr int kThirdBands = 27;

// Bands: centres (Hz), Q. The octave node uses the table above; the
// third-octave node uses 27 bands centred on the metric's third-octave bands
// (50 Hz x 2^((k + 0.5) / 3)), Q = 4.32.
class GraphicEq final : public SegmentedNode {
public:
    GraphicEq() : GraphicEq(std::vector<double>(kEqHz.begin(), kEqHz.end()), 1.41421356237) {}
    GraphicEq(std::vector<double> hz, double q)
        : SegmentedNode(hz.size() + 1), hz_(std::move(hz)), q_(q), bands_(hz_.size()), out_gain_(static_cast<uint32_t>(hz_.size())) {}

protected:
    void on_reset() noexcept override {
        for (auto& b : bands_) b.z1 = b.z2 = 0.0;
        update();
    }
    void on_parameter(uint32_t, double) noexcept override { update(); }

    void render(const NodeIO& io, uint32_t offset, uint32_t count) noexcept override {
        const float* in = input_channel(io, 0, 0);
        float* out = output_channel(io, 0, 0);
        if (out == nullptr) return;
        for (uint32_t i = 0; i < count; ++i) {
            double x = in != nullptr ? static_cast<double>(in[offset + i]) : 0.0;
            for (auto& b : bands_) {
                if (!b.on) continue;
                const double y = b.b0 * x + b.z1;   // transposed direct form II
                b.z1 = b.b1 * x - b.a1 * y + b.z2;
                b.z2 = b.b2 * x - b.a2 * y;
                x = y;
            }
            out[offset + i] = static_cast<float>(x * gain_);
        }
        for (auto& b : bands_) {
            if (std::fabs(b.z1) < 1e-25 && std::fabs(b.z2) < 1e-25) b.z1 = b.z2 = 0.0;
        }
    }

private:
    struct Band {
        bool on = false;
        double b0 = 1, b1 = 0, b2 = 0, a1 = 0, a2 = 0, z1 = 0, z2 = 0;
    };

    void update() noexcept {
        const double sr = sample_rate();
        for (size_t k = 0; k < bands_.size(); ++k) {
            Band& b = bands_[k];
            const double g = param(static_cast<uint32_t>(k));
            b.on = std::fabs(g) > 1e-3 && hz_[k] < 0.45 * sr;
            if (!b.on) {
                b.z1 = b.z2 = 0.0;
                continue;
            }
            const double A = std::pow(10.0, g / 40.0);
            const double w = kTwoPi * hz_[k] / sr;
            const double alpha = std::sin(w) / (2.0 * q_);
            const double a0 = 1.0 + alpha / A;
            b.b0 = (1.0 + alpha * A) / a0;
            b.b1 = -2.0 * std::cos(w) / a0;
            b.b2 = (1.0 - alpha * A) / a0;
            b.a1 = -2.0 * std::cos(w) / a0;
            b.a2 = (1.0 - alpha / A) / a0;
        }
        gain_ = std::pow(10.0, param(out_gain_) / 20.0);
    }

    std::vector<double> hz_;
    double q_;
    std::vector<Band> bands_;
    uint32_t out_gain_;
    double gain_ = 1.0;
};

}  // namespace

NodeDescriptor make_graphic_eq_descriptor() {
    NodeDescriptor d;
    d.type = "sf.filter.graphic_eq";
    d.node_version = 1;
    d.label = "Graphic EQ";
    d.category = "filter";
    d.description = "10-band octave equaliser (31.5 Hz - 16 kHz): microphone / distance / room colouration.";
    d.ports = {audio_in("audio_in", 1), audio_out("audio_out", 1)};
    for (int k = 0; k < kEqBands; ++k) {
        const std::string n = kEqNames[static_cast<size_t>(k)];
        d.parameters.push_back(float_param("eq" + n + "_db", n + " Hz", "dB", 0.0, -24.0, 24.0, "linear", 0.0,
                                           UpdateRate::Block, "Peaking gain of the octave band centred here."));
    }
    d.parameters.push_back(float_param("gain_db", "Output gain", "dB", 0.0, -24.0, 24.0, "linear", 0.0, UpdateRate::Block));
    d.factory = [](const NodeCreateContext&) { return std::make_unique<GraphicEq>(); };
    return d;
}

NodeDescriptor make_third_octave_eq_descriptor() {
    NodeDescriptor d;
    d.type = "sf.filter.third_octave_eq";
    d.node_version = 1;
    d.label = "Third-octave EQ";
    d.category = "filter";
    d.description = "27-band 1/3-octave equaliser (56 Hz - 22 kHz): fine recording-chain colouration.";
    d.ports = {audio_in("audio_in", 1), audio_out("audio_out", 1)};
    for (int k = 0; k < kThirdBands; ++k) {
        const double hz = 50.0 * std::pow(2.0, (k + 0.5) / 3.0);
        const std::string n = std::to_string(k + 1);
        d.parameters.push_back(float_param("band" + n + "_db", std::to_string(static_cast<int>(std::lround(hz))) + " Hz", "dB",
                                           0.0, -24.0, 24.0, "linear", 0.0, UpdateRate::Block));
    }
    d.parameters.push_back(float_param("gain_db", "Output gain", "dB", 0.0, -24.0, 24.0, "linear", 0.0, UpdateRate::Block));
    d.factory = [](const NodeCreateContext&) {
        std::vector<double> hz;
        for (int k = 0; k < kThirdBands; ++k) hz.push_back(50.0 * std::pow(2.0, (k + 0.5) / 3.0));
        return std::make_unique<GraphicEq>(std::move(hz), 4.318);
    };
    return d;
}

}  // namespace sonoforge::dsp
