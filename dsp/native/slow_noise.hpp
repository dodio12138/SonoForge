#pragma once
// Slow random modulation with a *calibrated* depth, and the noise / level
// conventions shared by the source nodes.
//
// SlowNoise is white noise through two identical one-pole low-passes, written
// so that both states are exactly unit variance for every rate and sample
// rate. With p = exp(-2 pi rate / fs) and unit-variance white input g:
//   v <- p v + sqrt(1 - p^2) g                   Var v = 1
//   m <- p m + (1 - p^2) / sqrt(1 + p^2) v       Var m = 1
// (stationarity of m with m-gain c: E[v m] = rho = c / (1 - p^2) and
// p^2 + c^2 + 2 p^2 c rho = 1; solved by the c above, rho = 1 / sqrt(1 + p^2).) So "depth x SlowNoise" has a standard deviation of exactly
// `depth`. Autocorrelation at lag t: (1 + w t) exp(-w t), w = 2 pi rate.
// reset() draws (v, m) from the stationary joint distribution, so a sound
// does not start at its mean and wander off.
//
// Real-time safe: no allocation, no locks.

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>

#include "node_base.hpp"
#include "sonoforge/random.hpp"

namespace sonoforge::dsp {

// Standard normal deviate (Box-Muller, two uniforms per call).
inline double next_gaussian(Random& r) noexcept {
    const double u = 1.0 - r.next_unit();   // (0, 1]
    const double a = kTwoPi * r.next_unit();
    return std::sqrt(-2.0 * std::log(u)) * std::cos(a);
}

class SlowNoise {
public:
    void configure(double rate_hz, double sample_rate) noexcept {
        if (rate_hz == rate_ && sample_rate == sr_) return;
        rate_ = rate_hz;
        sr_ = sample_rate;
        const double x = kTwoPi * std::max(1e-6, rate_hz) / sample_rate;
        p_ = std::exp(-x);
        const double one_minus_p2 = -std::expm1(-2.0 * x);   // accurate for very slow rates
        in_ = std::sqrt(3.0 * one_minus_p2);                 // uniform [-1, 1) has variance 1/3
        c_ = one_minus_p2 / std::sqrt(1.0 + p_ * p_);
    }
    // Call after configure().
    void reset(uint64_t seed) noexcept {
        rng_.reseed(seed);
        const double rho = 1.0 / std::sqrt(1.0 + p_ * p_);
        v_ = next_gaussian(rng_);
        m_ = rho * v_ + std::sqrt(1.0 - rho * rho) * next_gaussian(rng_);
    }
    double next() noexcept {
        v_ = p_ * v_ + in_ * static_cast<double>(rng_.next_bipolar());
        m_ = p_ * m_ + c_ * v_;
        return m_;
    }

private:
    Random rng_;
    double rate_ = -1.0, sr_ = 0.0, p_ = 0.0, in_ = 0.0, c_ = 0.0, v_ = 0.0, m_ = 0.0;
};

// Turbulent / muscular unsteadiness: a slow surge plus a 6x faster ripple,
// still unit variance (0.8^2 + 0.6^2 = 1).
class Unsteadiness {
public:
    void configure(double rate_hz, double sample_rate) noexcept {
        slow_.configure(rate_hz, sample_rate);
        fast_.configure(6.0 * rate_hz, sample_rate);
    }
    void reset(uint64_t seed) noexcept {
        slow_.reset(derive_seed(seed, 1));
        fast_.reset(derive_seed(seed, 2));
    }
    double next() noexcept { return 0.8 * slow_.next() + 0.6 * fast_.next(); }

private:
    SlowNoise slow_, fast_;
};

inline constexpr double kDbPerNeper = 8.685889638065037;   // 20 / ln 10

// Log-normal gain whose level has a standard deviation of depth_db, for m ~
// N(0, 1). exp(s m - s^2) has E[gain^2] = 1: modulation moves energy around in
// time without changing the average power, and the gain never exceeds
// exp(m^2 / 4) however large the depth.
inline double lognormal_gain(double depth_db, double m) noexcept {
    const double s = depth_db / kDbPerNeper;
    return std::exp(s * (m - s));
}
// The same for an event rate or a power: 10 log10 has std depth_db, mean 1.
inline double lognormal_rate(double depth_db, double m) noexcept {
    const double s = 2.0 * depth_db / kDbPerNeper;
    return std::exp(s * (m - 0.5 * s));
}

// Fixed small irregularity of a rotor (unequal blades, poles, eccentricity):
// a unit-rms function of the shaft angle, drawn once per node.
class RevolutionProfile {
public:
    void reset(uint64_t seed) noexcept {
        Random r(seed);
        double sum = 0.0;
        for (size_t k = 0; k < kOrders; ++k) {
            amp_[k] = (0.3 + 0.7 * r.next_unit()) / static_cast<double>(k + 1);
            phase_[k] = r.next_unit();
            sum += 0.5 * amp_[k] * amp_[k];
        }
        for (auto& a : amp_) a /= std::sqrt(sum);
    }
    double at(double revolution) const noexcept {
        double y = 0.0;
        for (size_t k = 0; k < kOrders; ++k) {
            y += amp_[k] * std::sin(kTwoPi * (static_cast<double>(k + 1) * revolution + phase_[k]));
        }
        return y;
    }

private:
    static constexpr size_t kOrders = 4;
    std::array<double, kOrders> amp_{}, phase_{};
};

// White noise of constant amplitude spreads its power up to fs / 2, so its
// spectral density - and the level of anything filtered out of it - falls 3 dB
// per doubling of the sample rate. Multiplying by this keeps the density of
// the 48 kHz case.
inline double white_noise_gain(double sample_rate) noexcept { return std::sqrt(sample_rate / 48000.0); }

// Gain that brings uniform white noise through the TPT band-pass `f`
// (physics::Svf::band, unity peak gain) to rms 1. The bilinear band-pass passes
// a power fraction g k / (1 + g k + g^2) = k a2 of white noise (exact).
template <class Svf>
inline double unit_band_gain(const Svf& f) noexcept {
    return std::sqrt(3.0 / std::max(1e-12, f.k * f.a2));
}

// Output overload guard: the identity up to |y| = 8 (+18 dBFS), then a smooth
// approach to 64 (+36 dBFS). Physical laws such as U^4 span more than 120 dB
// inside the legal parameter ranges; this keeps every setting finite and of a
// magnitude downstream nodes can handle, and never touches normal levels.
inline double soft_ceiling(double y) noexcept {
    constexpr double knee = 8.0, room = 56.0;
    const double a = std::fabs(y);
    if (a <= knee) return y;
    return std::copysign(knee + room * std::tanh((a - knee) / room), y);
}

}  // namespace sonoforge::dsp
