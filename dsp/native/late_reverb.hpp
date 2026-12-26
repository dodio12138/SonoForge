#pragma once
// Late reverberation shared by sf.effect.space and sf.effect.room.
//
//   input -> 6 series all-pass diffusers -> 16-line feedback delay network
//            (orthogonal Hadamard feedback, per-line absorption) -> two
//            uncorrelated output sums
//
// Why this shape:
//   * Echo density. A small FDN alone returns a handful of separate echoes in
//     the first 100 ms, which impacts expose as grains. Every all-pass splits
//     each echo into a decaying train, every pass through the Hadamard matrix
//     (all entries +-1/4) multiplies the number of paths by 16.
//   * Decay time per band (Jot & Chaigne 1991). For a T60 of T(f) seconds the
//     signal must lose 60 / T(f) dB per second, so a line of d seconds gets the
//     gain  -60 d / T(f) dB.  T(f) is given in three bands; the line filter is
//     g_mid * low shelf (300 Hz) * high shelf, second order. The gain in dB of a
//     shelf is close to proportional to its plateau, so all lines agree on
//     T(f) between the plateaus too.
//   * Stability. The analog shelves are monotonic and at least two octaves
//     apart, which keeps the product between the smallest and the largest of
//     the three plateau gains; all are < 1 and the feedback matrix is
//     orthogonal, so the loop always decays.
//   * Slow modulation. Four of the 16 lines breathe by +-0.1 ms at
//     0.23 - 0.53 Hz to keep the modes from ringing at fixed pitches. The
//     Doppler shift is at most 2 pi * 0.53 Hz * 0.1 ms = 0.033 % (0.6 cent) for
//     sound that went through such a line. They are read with 6-point Lagrange
//     interpolation (< 0.2 dB loss at 10 kHz / 48 kHz), so the high-frequency
//     T60 stays right.
//
// Buffers are allocated in prepare(); everything else is real-time safe. All
// state advances per sample, so output does not depend on the block size.

#include <algorithm>
#include <array>
#include <bit>
#include <cmath>
#include <cstdint>
#include <vector>

#include "node_base.hpp"

namespace sonoforge::dsp {

struct LateDecay {
    double low = 0.5;            // T60 in seconds below ~300 Hz
    double mid = 0.5;
    double high = 0.3;           // T60 in seconds above high_hz
    double high_hz = 3500.0;     // centre of the high transition
};

class LateReverb {
public:
    static constexpr int kLines = 16;
    static constexpr int kDiffusers = 6;
    static constexpr double kMeanLineMs = 36.4;  // at scale 1

    // `max_scale`: largest scale configure() will be called with.
    void prepare(double sample_rate, double max_scale) {
        sr_ = sample_rate;
        const auto allocate = [&](std::vector<double>& buffer, double ms) {
            const double frames = std::ceil(ms * max_scale * sr_ / 1000.0) + 2.0 * depth_frames() + 8.0;
            buffer.assign(std::bit_ceil(static_cast<size_t>(frames)), 0.0);
        };
        for (size_t l = 0; l < kLines; ++l) allocate(lines_[l], kLineMs[l]);
        for (size_t d = 0; d < kDiffusers; ++d) allocate(diffusers_[d], kDiffuserMs[d]);
        for (size_t m = 0; m < kModulated.size(); ++m) {
            const double w = kTwoPi * kModHz[m] / sr_;
            mod_cos_[m] = std::cos(w);
            mod_sin_[m] = std::sin(w);
        }
        reset();
    }

    void reset() noexcept {
        for (auto& b : lines_) std::fill(b.begin(), b.end(), 0.0);
        for (auto& b : diffusers_) std::fill(b.begin(), b.end(), 0.0);
        for (auto* s : {&low1_, &low2_, &high1_, &high2_}) s->fill(0.0);
        for (size_t m = 0; m < kModulated.size(); ++m) {  // LFOs start at spread phases
            mod_x_[m] = std::cos(1.7 * static_cast<double>(m));
            mod_y_[m] = std::sin(1.7 * static_cast<double>(m));
        }
        pos_ = 0;
    }

    // scale stretches all delay lines (room size); lengths follow the sample rate.
    void configure(double scale, const LateDecay& decay) noexcept {
        const double t_low = std::max(0.02, decay.low), t_mid = std::max(0.02, decay.mid),
                     t_high = std::max(0.02, decay.high);
        const Shelf low(300.0, sr_), high(decay.high_hz, sr_);
        for (size_t l = 0; l < kLines; ++l) {
            const double limit = static_cast<double>(lines_[l].size()) - depth_frames() - 6.0;
            const double frames = std::clamp(std::round(kLineMs[l] * scale * sr_ / 1000.0), depth_frames() + 4.0, limit);
            line_len_[l] = static_cast<size_t>(frames);
            const double db_per_t60 = -60.0 * frames / sr_;
            const double mid_db = db_per_t60 / t_mid;
            Biquad lo = low.low_shelf(db_per_t60 / t_low - mid_db);
            const Biquad hi = high.high_shelf(db_per_t60 / t_high - mid_db);
            const double g = std::pow(10.0, mid_db / 20.0);
            lo.b0 *= g;
            lo.b1 *= g;
            lo.b2 *= g;
            store(low_, l, lo);
            store(high_, l, hi);
        }
        // An all-pass of M frames and gain g rings with T60 = 3 M / -log10(g);
        // keep that well below the shortest requested decay.
        const double t_min = std::min({t_low, t_mid, t_high});
        for (size_t d = 0; d < kDiffusers; ++d) {
            const double frames = std::clamp(std::round(kDiffuserMs[d] * scale * sr_ / 1000.0), 1.0,
                                             static_cast<double>(diffusers_[d].size()) - 2.0);
            diffuser_len_[d] = static_cast<size_t>(frames);
            diffuser_gain_[d] = std::min(0.62, std::pow(10.0, -3.0 * frames / sr_ / (0.4 * t_min)));
        }
    }

    // One sample. The two outputs carry the same energy and are uncorrelated;
    // `a` alone is the mono output.
    void process(double x, double& a, double& b) noexcept {
        for (size_t d = 0; d < kDiffusers; ++d) {
            auto& buffer = diffusers_[d];
            const size_t mask = buffer.size() - 1;
            const double delayed = buffer[(pos_ - diffuser_len_[d]) & mask];
            const double v = x + diffuser_gain_[d] * delayed;
            buffer[pos_ & mask] = v;
            x = delayed - diffuser_gain_[d] * v;
        }

        alignas(32) std::array<double, kLines> y;
        for (size_t l = 0; l < kLines; ++l) {
            const auto& buffer = lines_[l];
            y[l] = buffer[(pos_ - line_len_[l]) & (buffer.size() - 1)];
        }
        for (size_t m = 0; m < kModulated.size(); ++m) {
            const size_t l = kModulated[m];
            const double c = mod_x_[m] * mod_cos_[m] - mod_y_[m] * mod_sin_[m];
            mod_y_[m] = mod_x_[m] * mod_sin_[m] + mod_y_[m] * mod_cos_[m];
            mod_x_[m] = c;
            y[l] = read_fractional(lines_[l], static_cast<double>(line_len_[l]) + depth_frames() * mod_y_[m]);
        }

        double even = 0.0, odd = 0.0;
        for (size_t l = 0; l < kLines; l += 2) {
            even += kOutSign[l] * y[l];
            odd += kOutSign[l + 1] * y[l + 1];
        }
        a = even + odd;
        b = even - odd;

        // Absorption: two transposed direct form II biquads per line.
        for (size_t l = 0; l < kLines; ++l) {
            const double in = y[l];
            const double p = low_.b0[l] * in + low1_[l];
            low1_[l] = low_.b1[l] * in - low_.a1[l] * p + low2_[l];
            low2_[l] = low_.b2[l] * in - low_.a2[l] * p;
            const double q = high_.b0[l] * p + high1_[l];
            high1_[l] = high_.b1[l] * p - high_.a1[l] * q + high2_[l];
            high2_[l] = high_.b2[l] * p - high_.a2[l] * q;
            y[l] = q;
        }
        // Fast Walsh-Hadamard transform, scaled to be orthogonal (1 / sqrt(16)).
        for (size_t h = 1; h < kLines; h *= 2) {
            for (size_t i = 0; i < kLines; i += 2 * h) {
                for (size_t j = i; j < i + h; ++j) {
                    const double u = y[j], v = y[j + h];
                    y[j] = u + v;
                    y[j + h] = u - v;
                }
            }
        }
        for (size_t l = 0; l < kLines; ++l) {
            auto& buffer = lines_[l];
            buffer[pos_ & (buffer.size() - 1)] = 0.25 * y[l] + kInSign[l] * x;
        }
        ++pos_;
        if ((pos_ & 63) == 0) flush_denormals();  // counted from reset: block-size independent
    }

private:
    struct Biquad {
        double b0 = 1, b1 = 0, b2 = 0, a1 = 0, a2 = 0;
    };
    struct BiquadBank {
        std::array<double, kLines> b0{}, b1{}, b2{}, a1{}, a2{};
    };
    static void store(BiquadBank& bank, size_t l, const Biquad& q) noexcept {
        bank.b0[l] = q.b0;
        bank.b1[l] = q.b1;
        bank.b2[l] = q.b2;
        bank.a1[l] = q.a1;
        bank.a2[l] = q.a2;
    }

    // Second-order shelving filters (bilinear transform of the analog
    // Butterworth-slope shelf, R. Bristow-Johnson's audio EQ cookbook, S = 1).
    struct Shelf {
        double c, alpha;
        Shelf(double hz, double sr) noexcept {
            const double w = kTwoPi * std::min(hz, 0.45 * sr) / sr;
            c = std::cos(w);
            alpha = std::sin(w) * 0.5 * std::sqrt(2.0);
        }
        Biquad low_shelf(double db) const noexcept { return make(db, c); }
        // The mirror image of the low shelf around the centre frequency.
        Biquad high_shelf(double db) const noexcept {
            Biquad q = make(db, -c);
            q.b1 = -q.b1;
            q.a1 = -q.a1;
            return q;
        }

    private:
        Biquad make(double db, double cosw) const noexcept {
            const double A = std::pow(10.0, db / 40.0);
            const double r = 2.0 * std::sqrt(A) * alpha;
            const double a0 = 1.0 / ((A + 1.0) + (A - 1.0) * cosw + r);
            Biquad q;
            q.b0 = A * ((A + 1.0) - (A - 1.0) * cosw + r) * a0;
            q.b1 = 2.0 * A * ((A - 1.0) - (A + 1.0) * cosw) * a0;
            q.b2 = A * ((A + 1.0) - (A - 1.0) * cosw - r) * a0;
            q.a1 = -2.0 * ((A - 1.0) + (A + 1.0) * cosw) * a0;
            q.a2 = ((A + 1.0) + (A - 1.0) * cosw - r) * a0;
            return q;
        }
    };

    double depth_frames() const noexcept { return 0.1e-3 * sr_; }

    // 6-point (5th order) Lagrange interpolation at `delay` >= 3 frames.
    double read_fractional(const std::vector<double>& buffer, double delay) const noexcept {
        const auto whole = static_cast<size_t>(delay);
        const double t = delay - static_cast<double>(whole);  // between points 2 and 3
        const size_t mask = buffer.size() - 1;
        const auto at = [&](size_t k) { return buffer[(pos_ - (whole - 2 + k)) & mask]; };
        const double p2 = t + 2.0, p1 = t + 1.0, m1 = t - 1.0, m2 = t - 2.0, m3 = t - 3.0;
        const double left = p2 * p1 * t, right = m1 * m2 * m3;
        return -p1 * t * right / 120.0 * at(0) + p2 * t * right / 24.0 * at(1) - p2 * p1 * right / 12.0 * at(2) +
               left * m2 * m3 / 12.0 * at(3) - left * m1 * m3 / 24.0 * at(4) + left * m1 * m2 / 120.0 * at(5);
    }

    void flush_denormals() noexcept {
        for (auto* s : {&low1_, &low2_, &high1_, &high2_}) {
            for (double& v : *s) {
                if (std::fabs(v) < 1e-30) v = 0.0;
            }
        }
    }

    // Spread over 1.7 octaves with no common ratios.
    static constexpr std::array<double, kLines> kLineMs = {17.3, 19.9, 22.1, 24.7, 27.1, 29.3, 31.7, 34.3,
                                                           36.7, 39.1, 41.9, 44.3, 47.1, 50.3, 53.9, 57.7};
    static constexpr std::array<double, kDiffusers> kDiffuserMs = {0.53, 1.19, 2.31, 3.73, 5.87, 9.13};
    static constexpr std::array<double, kLines> kInSign = {1, 1, -1, 1, -1, -1, 1, 1, 1, -1, 1, -1, 1, 1, -1, -1};
    static constexpr std::array<double, kLines> kOutSign = {1, -1, 1, 1, 1, -1, -1, -1, 1, 1, -1, 1, -1, 1, 1, -1};
    static constexpr std::array<size_t, 4> kModulated = {2, 7, 9, 12};
    static constexpr std::array<double, 4> kModHz = {0.23, 0.31, 0.41, 0.53};

    double sr_ = 48000.0;
    std::array<std::vector<double>, kLines> lines_;
    std::array<std::vector<double>, kDiffusers> diffusers_;
    std::array<size_t, kLines> line_len_{};
    std::array<size_t, kDiffusers> diffuser_len_{};
    std::array<double, kDiffusers> diffuser_gain_{};
    BiquadBank low_, high_;
    std::array<double, kLines> low1_{}, low2_{}, high1_{}, high2_{};
    std::array<double, 4> mod_x_{}, mod_y_{}, mod_cos_{}, mod_sin_{};
    size_t pos_ = 0;
};

}  // namespace sonoforge::dsp
