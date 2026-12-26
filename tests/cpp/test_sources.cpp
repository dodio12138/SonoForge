// Source nodes (water, air, blasts, engines, textures, recording chain):
// declared modulation depth = measured depth, bubble damping, no strictly
// periodic sources, shot-to-shot variation, sample-rate independent levels,
// parameter extremes, block independence.

#include <complex>
#include <map>

#include "../../dsp/native/slow_noise.hpp"
#include "sonoforge/execution_plan.hpp"
#include "test_helpers.hpp"

using namespace sonoforge;
using sf_test::max_abs_diff;
using sf_test::project_from_text;
using sf_test::render;
using sf_test::rms;

namespace {

constexpr double kTau = 6.283185307179586;
using Signal = std::vector<float>;

struct Spec {
    std::string type, params = "{}";
    double seconds = 1.0;
    int sr = 48000;
    uint64_t seed = 1;
    std::vector<int> triggers = {};
    std::string source = "";          // effect input: node type ("" = none)
    std::string source_params = "{}";
    int channels = 1;
};

Project project(const Spec& s) {
    std::string events;
    for (size_t k = 0; k < s.triggers.size(); ++k) {
        events += std::string(k ? "," : "") + R"({"frame": )" + std::to_string(s.triggers[k]) +
                  R"(, "target": {"node": "n", "port": "trigger"}, "type": "trigger", "event_id": )" + std::to_string(k + 1) + "}";
    }
    std::string src, conn;
    if (!s.source.empty()) {
        src = R"({"id": "src", "type": ")" + s.source + R"(", "node_version": 1, "parameters": )" + s.source_params + "},";
        conn = R"({"from": {"node": "src", "port": "audio_out"}, "to": {"node": "n", "port": "audio_in"}},)";
    }
    return project_from_text(R"({"format": "sonoforge.soundgraph", "schema_version": "0.1.0", "engine_min_version": "0.1.0",
      "project_id": "t", "name": "t",
      "audio": {"sample_rate": )" + std::to_string(s.sr) + R"(, "output_channels": )" + std::to_string(s.channels) + R"(, "max_block_frames": 256},
      "seed": )" + std::to_string(s.seed) + R"(, "nodes": [)" + src + R"(
        {"id": "n", "type": ")" + s.type + R"(", "node_version": 1, "parameters": )" + s.params + R"(},
        {"id": "out", "type": "sf.io.output", "node_version": 1, "parameters": {}}],
      "connections": [)" + conn + R"({"from": {"node": "n", "port": "audio_out"}, "to": {"node": "out", "port": "audio_in"}}],
      "events": [)" + events + R"(],
      "render": {"mode": "fixed", "duration_frames": )" + std::to_string(static_cast<int64_t>(s.seconds * s.sr)) + "}}");
}
Signal run(const Spec& s) { return render(project(s)).channels[0]; }

double db(double x) { return 20.0 * std::log10(std::max(1e-30, std::fabs(x))); }
double level_db(const Signal& x) { return db(rms(x, 0, x.size())); }

struct Stats {
    double n = 0, sum = 0, sq = 0;
    void add(double x) { n += 1, sum += x, sq += x * x; }
    double mean() const { return sum / n; }
    double sd() const { return std::sqrt(std::max(0.0, sq / n - mean() * mean())); }
};

// Std (dB) of the gain that `with` applies relative to `without`: both renders
// use the same random streams, so their sample-wise ratio is the exact gain.
double gain_sd_db(Spec s, const std::string& with, const std::string& without, int seeds = 4) {
    Stats st;
    for (int k = 0; k < seeds; ++k) {
        s.seed = static_cast<uint64_t>(k + 1);
        s.params = with;
        const Signal a = run(s);
        s.params = without;
        const Signal b = run(s);
        double peak = 0.0;
        for (float v : b) peak = std::max(peak, std::fabs(static_cast<double>(v)));
        for (size_t i = 0; i < a.size(); ++i) {
            if (std::fabs(b[i]) > 1e-2 * peak && a[i] != 0.0f) st.add(db(static_cast<double>(a[i]) / b[i]));
        }
    }
    return st.sd();
}

void expect_near(const std::string& what, double value, double target, double tol) {
    if (!(std::fabs(value - target) <= tol)) {
        sf_test::report(__FILE__, __LINE__, what + ": " + std::to_string(value) + ", expected " + std::to_string(target) +
                                                " +- " + std::to_string(tol));
    }
}
void expect_range(const std::string& what, double value, double lo, double hi) {
    if (!(value >= lo && value <= hi)) {
        sf_test::report(__FILE__, __LINE__, what + ": " + std::to_string(value) + ", expected " + std::to_string(lo) + " .. " +
                                                std::to_string(hi));
    }
}

void fft(std::vector<std::complex<double>>& a) {
    const size_t n = a.size();
    for (size_t i = 1, j = 0; i < n; ++i) {
        size_t bit = n >> 1;
        for (; j & bit; bit >>= 1) j ^= bit;
        j ^= bit;
        if (i < j) std::swap(a[i], a[j]);
    }
    for (size_t len = 2; len <= n; len <<= 1) {
        std::vector<std::complex<double>> w(len / 2);
        for (size_t k = 0; k < len / 2; ++k) w[k] = std::polar(1.0, -kTau * double(k) / double(len));
        for (size_t i = 0; i < n; i += len) {
            for (size_t k = 0; k < len / 2; ++k) {
                const auto u = a[i + k], v = a[i + k + len / 2] * w[k];
                a[i + k] = u + v;
                a[i + k + len / 2] = u - v;
            }
        }
    }
}
// Hann-windowed power spectrum of the first 2^k samples that fit.
std::vector<double> power(const Signal& x, size_t begin = 0) {
    size_t n = 1;
    while (n * 2 <= x.size() - begin) n *= 2;
    std::vector<std::complex<double>> a(n);
    for (size_t i = 0; i < n; ++i) a[i] = double(x[begin + i]) * (0.5 - 0.5 * std::cos(kTau * double(i) / double(n)));
    fft(a);
    std::vector<double> p(n / 2);
    for (size_t i = 0; i < n / 2; ++i) p[i] = std::norm(a[i]) / double(n) / double(n);
    return p;
}
double band_db(const std::vector<double>& p, double sr, double lo, double hi) {
    const double df = sr / 2.0 / double(p.size());
    double s = 0.0;
    for (size_t i = 1; i < p.size(); ++i) {
        if (double(i) * df >= lo && double(i) * df < hi) s += p[i];
    }
    return 10.0 * std::log10(s + 1e-30);
}
// Width (Hz) around the strongest line near f0 that holds half its energy.
double line_width(const Signal& x, double f0, double span) {
    const auto p = power(x);
    const double df = 24000.0 / double(p.size());
    const auto lo = static_cast<size_t>((f0 - span) / df), hi = static_cast<size_t>((f0 + span) / df);
    double total = 0.0;
    size_t top = lo;
    for (size_t i = lo; i < hi; ++i) {
        total += p[i];
        if (p[i] > p[top]) top = i;
    }
    double s = p[top];
    size_t w = 0;
    while (s < 0.5 * total && top > w + 1) {
        ++w;
        s += p[top - w] + p[top + w];
    }
    return (2.0 * double(w) + 1.0) * df;
}

// Std of the 0.25 s frame level (dB).
double frame_sd(const Signal& x, int sr = 48000) {
    Stats st;
    const size_t n = static_cast<size_t>(sr / 4);
    for (size_t a = 0; a + n <= x.size(); a += n) st.add(db(rms(x, a, a + n)));
    return st.sd();
}

double max_xcorr(const Signal& a, const Signal& b, int lag) {
    double best = 0.0, ea = 0.0, eb = 0.0;
    for (float v : a) ea += double(v) * v;
    for (float v : b) eb += double(v) * v;
    for (int k = -lag; k <= lag; ++k) {
        double s = 0.0;
        for (size_t i = 0; i < a.size(); ++i) {
            const auto j = static_cast<ptrdiff_t>(i) + k;
            if (j >= 0 && j < static_cast<ptrdiff_t>(b.size())) s += double(a[i]) * b[static_cast<size_t>(j)];
        }
        best = std::max(best, std::fabs(s));
    }
    return best / std::sqrt(ea * eb + 1e-30);
}

const std::vector<std::string> kOwnTypes = {
    "sf.physics.liquid", "sf.physics.aero",   "sf.physics.blast",   "sf.physics.engine", "sf.source.texture", "sf.source.tone",
    "sf.effect.motion",  "sf.effect.recorder", "sf.utility.drift",  "sf.source.wind",    "sf.source.crackle", "sf.excitation.friction",
    "sf.excitation.periodic", "sf.source.noise"};

}  // namespace

// ---- slow noise -------------------------------------------------------------

TEST(slow_noise_is_unit_variance_from_the_first_sample) {
    for (double sr : {8000.0, 48000.0, 96000.0}) {
        for (double rate : {0.05, 1.0, 20.0, 200.0}) {
            Stats first, later, corr;
            const int lag = std::max(1, static_cast<int>(sr / (kTau * rate)));   // 1 / w
            const int steps = std::min(lag, 4000);
            for (uint64_t s = 0; s < 6000; ++s) {
                dsp::SlowNoise n;
                n.configure(rate, sr);
                n.reset(derive_seed(s, 77));
                const double a = n.next();
                double b = a;
                for (int i = 0; i < steps; ++i) b = n.next();
                first.add(a);
                later.add(b);
                corr.add(a * b);
            }
            const std::string at = " rate " + std::to_string(rate) + " fs " + std::to_string(sr);
            expect_near("std at start" + at, first.sd(), 1.0, 0.035);
            expect_near("std later" + at, later.sd(), 1.0, 0.035);
            expect_near("mean" + at, first.mean(), 0.0, 0.05);
            const double wt = kTau * rate * steps / sr;   // autocorrelation (1 + w t) exp(-w t)
            expect_near("autocorrelation" + at, corr.mean(), (1.0 + wt) * std::exp(-wt), 0.06);
        }
    }
}

TEST(slow_noise_keeps_its_variance_when_the_rate_changes) {
    Stats st;
    for (uint64_t s = 0; s < 4000; ++s) {
        dsp::SlowNoise n;
        n.configure(1.0, 48000.0);
        n.reset(s);
        for (int i = 0; i < 50; ++i) n.next();
        n.configure(400.0, 48000.0);
        for (int i = 0; i < 100; ++i) st.add(n.next());
    }
    expect_near("std after a rate jump", st.sd(), 1.0, 0.04);
}

TEST(lognormal_gain_has_the_declared_depth_and_unit_power) {
    Random r(5);
    for (double depth : {1.0, 4.0, 8.0}) {
        Stats level, rate_level, power_mean, rate_mean;
        for (int i = 0; i < 400000; ++i) {
            const double m = dsp::next_gaussian(r);
            const double g = dsp::lognormal_gain(depth, m), q = dsp::lognormal_rate(depth, m);
            level.add(db(g));
            rate_level.add(10.0 * std::log10(q));
            power_mean.add(g * g);
            rate_mean.add(q);
        }
        expect_near("gain depth", level.sd(), depth, 0.01 * depth);
        expect_near("rate depth", rate_level.sd(), depth, 0.01 * depth);
        if (depth < 6.0) {   // beyond that the mean of a log-normal needs astronomically many samples
            expect_near("mean power", power_mean.mean(), 1.0, 0.03);
            expect_near("mean rate", rate_mean.mean(), 1.0, 0.03);
        }
    }
    CHECK_EQ(dsp::soft_ceiling(-7.9), -7.9);
    CHECK(dsp::soft_ceiling(1e9) <= 64.0);
}

// ---- declared depth = measured depth ----------------------------------------

TEST(drift_depth_and_flutter_match_the_parameters) {
    for (int sr : {24000, 48000, 96000}) {
        Spec s{"sf.utility.drift", "", 20.0, sr};
        s.source = "sf.source.sine";
        s.source_params = R"({"frequency_hz": 1000, "gain": 0.2})";
        const std::string at = " fs " + std::to_string(sr);
        expect_near("drift 4 dB" + at, gain_sd_db(s, R"({"rate_hz": 5, "depth_db": 4})", R"({"rate_hz": 5, "depth_db": 0})"), 4.0, 0.35);
        expect_near("drift 12 dB" + at, gain_sd_db(s, R"({"rate_hz": 20, "depth_db": 12})", R"({"rate_hz": 20, "depth_db": 0})"), 12.0, 0.8);
        expect_near("flutter 10 dB" + at, gain_sd_db(s, R"({"depth_db": 0, "flutter_db": 10})", R"({"depth_db": 0})"), 10.0, 0.7);
    }
}

TEST(texture_depth_matches_at_every_coherence) {
    for (int sr : {48000, 96000}) {
        for (const char* coh : {"0", "0.5", "1"}) {
            const std::string common = std::string(R"({"grain_density": 0, "drift": 0, "mod_rate_hz": 15, "coherence": )") + coh +
                R"(, "band500_db": -80, "band2k_db": -80, "band4k_db": -80, "band8k_db": -80, "mod_depth_db": )";
            Spec s{"sf.source.texture", "", 12.0, sr};
            expect_near(std::string("texture 10 dB, coherence ") + coh, gain_sd_db(s, common + "10}", common + "0}"), 10.0, 0.7);
        }
    }
}

TEST(source_unsteadiness_matches_the_parameters) {
    Spec jet{"sf.physics.aero", "", 20.0};
    expect_near("aero 3 dB", gain_sd_db(jet, R"({"pattern": "flow", "unsteady_hz": 6, "unsteady_db": 3})",
                                        R"({"pattern": "flow", "unsteady_hz": 6, "unsteady_db": 0})"), 3.0, 0.25);
    Spec motor{"sf.physics.engine", "", 40.0};
    expect_near("engine 3 dB", gain_sd_db(motor, R"({"kind": "electric", "unsteady_db": 3})", R"({"kind": "electric", "unsteady_db": 0})"), 3.0, 0.35);
    Spec wind{"sf.source.wind", "", 40.0};
    expect_near("wind 3 dB", gain_sd_db(wind, R"({"turbulence_db": 3})", R"({"turbulence_db": 0})"), 3.0, 0.35);
}

TEST(engine_hunting_matches_the_parameter) {
    // Speed read from the zero crossings of a one-pole motor's whine (100 Hz).
    Stats st;
    for (uint64_t seed = 1; seed <= 8; ++seed) {
        Spec s{"sf.physics.engine", R"({"kind": "electric", "rpm": 6000, "poles": 1, "load": 0, "mech_db": -80, "intake_db": -80,
                                        "asymmetry": 0, "unsteady_db": 0, "hunting_pct": 3})", 40.0};
        s.seed = seed;
        const Signal x = run(s);
        double last = -1.0;
        for (size_t i = 1; i < x.size(); ++i) {
            if (x[i - 1] < 0.0f && x[i] >= 0.0f) {
                const double t = double(i) - double(x[i]) / (double(x[i]) - x[i - 1]);
                if (last > 0.0) st.add(48000.0 / (t - last));
                last = t;
            }
        }
    }
    expect_near("mean speed (Hz)", st.mean(), 100.0, 0.7);
    expect_near("hunting (%)", 100.0 * st.sd() / st.mean(), 3.0, 0.35);
}

// ---- liquid -----------------------------------------------------------------

TEST(bubble_decay_follows_radiation_and_thermal_damping) {
    for (double mm : {1.0, 3.0, 10.0}) {
        Spec s{"sf.physics.liquid", R"({"pattern": "drip", "rate": 0, "bubble_probability": 1, "impact_db": -80, "rise": 0, "radius_min_mm": )" +
                                        std::to_string(mm) + R"(, "radius_max_mm": )" + std::to_string(mm * 1.0001) + "}", 0.3};
        s.triggers = {0};
        const Signal x = run(s);
        const double r = mm / 1000.0, d = 0.13 / r + 0.0072 * std::pow(r, -1.5);
        // Energy ratio of two windows of whole periods, one decay time apart.
        const double period = 48000.0 * r / 3.26;
        const auto win = static_cast<size_t>(std::lround(std::round(24000.0 / d / period) * period));
        const double measured = std::log(rms(x, 0, win) / rms(x, win, 2 * win)) / (double(win) / 48000.0);
        expect_near("decay rate of a " + std::to_string(mm) + " mm bubble", measured / d, 1.0, 0.04);
        // Never less than radiation alone, pi f0 (w0 r / c).
        CHECK(measured > 3.14159 * (3.26 / r) * (kTau * 3.26 / 1481.0) * 0.9);
    }
}

TEST(dense_bubbles_are_not_cut_off) {
    // Independent bubbles add in power: 8x the rate = +9 dB, unless voices are
    // recycled while they still ring.
    auto level = [&](const char* rate) {
        double p = 0.0;
        for (uint64_t seed = 1; seed <= 4; ++seed) {
            Spec s{"sf.physics.liquid", std::string(R"({"pattern": "stream", "radius_min_mm": 2, "radius_max_mm": 12, "size_slope": 1,
                "impact_db": -80, "unsteady_db": 0, "gain_db": -10, "rate": )") + rate + "}", 10.0};
            s.seed = seed;
            const Signal x = run(s);
            p += std::pow(rms(x, 0, x.size()), 2.0);
        }
        return 10.0 * std::log10(p);
    };
    expect_near("8x bubble rate (dB)", level("4000") - level("500"), 9.03, 0.6);
}

TEST(drops_differ_from_each_other) {
    // Surface clicks only: level and colour vary from drop to drop.
    auto spread = [&](const char* variation) {
        Stats lev, colour;
        for (uint64_t seed = 1; seed <= 40; ++seed) {
            Spec s{"sf.physics.liquid", std::string(R"({"pattern": "drip", "rate": 0, "bubble_probability": 0, "impact_db": 0, "drop_variation": )") +
                                            variation + "}", 0.1};
            s.seed = seed;
            s.triggers = {0};
            const Signal x = run(s);
            const auto p = power(x);
            lev.add(level_db(x));
            colour.add(band_db(p, 48000, 6000, 20000) - band_db(p, 48000, 200, 3000));
        }
        return std::pair{lev.sd(), colour.sd()};
    };
    const auto with = spread("1"), without = spread("0");
    CHECK(with.first > 1.3 * without.first);
    CHECK(with.second > 1.1 * without.second);
    expect_range("drop level spread (dB)", with.first, 1.0, 5.0);
}

TEST(vessel_rings_at_odd_harmonics) {
    auto spectrum = [&](const char* harmonics) {
        Spec s{"sf.physics.liquid", std::string(R"({"pattern": "pour", "rate": 3000, "radius_min_mm": 0.8, "radius_max_mm": 6, "vessel_hz": 400,
            "vessel_q": 12, "fill_time_s": 60, "hiss_db": -10, "vessel_harmonics": )") + harmonics + "}", 1.4};
        return power(run(s));
    };
    const auto on = spectrum("1"), off = spectrum("0");
    // Third resonance (1200 Hz, Q 4) appears; between the peaks little changes.
    const double at3 = band_db(on, 48000, 1150, 1270) - band_db(off, 48000, 1150, 1270);
    const double between = band_db(on, 48000, 600, 800) - band_db(off, 48000, 600, 800);
    CHECK(at3 > 3.0);
    CHECK(std::fabs(between) < 1.5);
}

// ---- steady sources are not strictly periodic -------------------------------

TEST(tones_are_wider_than_the_resolution_limit) {
    struct Case {
        const char *type, *live, *still;
        double hz;
    };
    const Case cases[] = {
        {"sf.physics.aero", R"({"pattern": "cavity", "speed": 16, "wake_db": -80})",
         R"({"pattern": "cavity", "speed": 16, "wake_db": -80, "unsteady_db": 0, "wander_pct": 0})", 183.2},
        {"sf.physics.aero", R"({"pattern": "fan", "rpm": 1400, "wake_db": -80})",
         R"({"pattern": "fan", "rpm": 1400, "wake_db": -80, "unsteady_db": 0, "wander_pct": 0, "asymmetry": 0})", 116.67},
        {"sf.physics.engine", R"({"kind": "electric", "rpm": 1400, "poles": 4, "mech_db": -80, "intake_db": -80})",
         R"({"kind": "electric", "rpm": 1400, "poles": 4, "mech_db": -80, "intake_db": -80, "hunting_pct": 0, "unsteady_db": 0, "asymmetry": 0})", 93.33},
    };
    for (const auto& c : cases) {
        Spec s{c.type, c.live, 21.9};   // 2^20 samples: 0.046 Hz per bin
        const double live = line_width(run(s), c.hz, 5.0);
        s.params = c.still;
        const double still = line_width(run(s), c.hz, 5.0);
        expect_range(std::string(c.live) + " line width (Hz)", live, 0.3, 3.0);
        expect_range(std::string(c.still) + " line width (Hz)", still, 0.0, 0.15);   // the parameters switch it off
    }
}

TEST(steady_sources_fluctuate_like_recordings) {
    auto sd = [&](const char* type, const char* params) {
        double sum = 0.0;
        for (uint64_t seed = 1; seed <= 4; ++seed) {
            Spec s{type, params, 15.0};
            s.seed = seed;
            sum += frame_sd(run(s));
        }
        return sum / 4.0;
    };
    // Recorded vacuum cleaners: 0.5 dB; the mains itself is far steadier.
    expect_range("fan", sd("sf.physics.aero", R"({"pattern": "fan", "rpm": 1400})"), 0.35, 1.2);
    expect_range("bottle", sd("sf.physics.aero", R"({"pattern": "cavity", "speed": 16})"), 0.35, 1.2);
    expect_range("jet", sd("sf.physics.aero", R"({"pattern": "flow"})"), 0.35, 1.2);
    expect_range("motor", sd("sf.physics.engine", R"({"kind": "electric", "rpm": 5000})"), 0.3, 1.0);
    expect_range("mains hum", sd("sf.source.tone", R"({"waveform": "hum"})"), 0.03, 0.3);
    expect_range("steady tone", sd("sf.source.tone", R"({"waveform": "sine"})"), 0.0, 0.01);
}

TEST(unequal_blades_add_shaft_rate_sidebands) {
    // 1500 rpm, 5 blades: blade passing 125 Hz, shaft 25 Hz.
    auto side = [&](const char* asym) {
        Spec s{"sf.physics.aero", std::string(R"({"pattern": "fan", "rpm": 1500, "wake_db": -80, "unsteady_db": 0, "wander_pct": 0, "asymmetry": )") + asym + "}", 3.0};
        const auto p = power(run(s));
        return std::max(band_db(p, 48000, 98, 102), band_db(p, 48000, 148, 152)) - band_db(p, 48000, 123, 127);
    };
    expect_range("sidebands (dB)", side("0.3"), -40.0, -12.0);
    CHECK(side("0") < -80.0);
}

TEST(motor_cooling_fan_turns_with_the_shaft) {
    // 7 blades on the shaft: 7 x 20 Hz = 140 Hz modulation whatever the pole count.
    Spec s{"sf.physics.engine", R"({"kind": "electric", "rpm": 1200, "poles": 8, "load": 0, "whine_db": -60, "mech_db": -80, "intake_db": 12,
                                     "hunting_pct": 0, "unsteady_db": 0})", 22.0};
    Signal x = run(s);
    for (auto& v : x) v = v * v;   // demodulate
    const auto p = power(x);
    const double at = band_db(p, 48000, 139.5, 140.5);
    CHECK(at > band_db(p, 48000, 141.5, 142.5) + 6.0);
    CHECK(at > band_db(p, 48000, 1119.5, 1120.5) + 6.0);   // the old, pole-multiplied rate
}

// ---- flow laws --------------------------------------------------------------

TEST(flow_noise_follows_its_speed_law) {
    auto level = [&](const std::string& params, bool trig) {
        double p = 0.0;
        for (uint64_t seed = 1; seed <= 12; ++seed) {
            Spec s{"sf.physics.aero", params, trig ? 0.5 : 2.0};
            s.seed = seed;
            if (trig) s.triggers = {0};
            const Signal x = run(s);
            p += std::pow(rms(x, 0, x.size()), 2.0);
        }
        return 10.0 * std::log10(p / 12.0);
    };
    auto jet = [&](const char* v, const char* d) {
        return level(std::string(R"({"pattern": "flow", "gain_db": -30, "unsteady_db": 0, "speed": )") + v + R"(, "diameter_mm": )" + d + "}", false);
    };
    expect_near("jet, 2x speed (U^4)", jet("40", "12") - jet("20", "12"), 24.08, 0.7);
    expect_near("jet, 2x nozzle (D)", jet("30", "24") - jet("30", "12"), 6.02, 0.7);
    auto swing = [&](const char* v, const char* part) {
        return level(std::string(R"({"pattern": "swing", "gain_db": -30, "unsteady_db": 0, "swing_variation": 0, "speed": )") + v + part, true);
    };
    const char* tone = R"(, "wake_db": -80})";
    const char* wake = R"(, "tone_db": -60, "wake_db": 12})";
    expect_near("swing, 2x speed, tone (v^3)", swing("40", tone) - swing("20", tone), 18.06, 1.0);
    expect_near("swing, 2x speed, wake (v^3)", swing("40", wake) - swing("20", wake), 18.06, 1.0);
}

TEST(swings_differ_and_peak_late) {
    Stats lev, centre;
    for (uint64_t seed = 1; seed <= 30; ++seed) {
        Spec s{"sf.physics.aero", R"({"pattern": "swing"})", 0.6};
        s.seed = seed;
        s.triggers = {0};
        const Signal x = run(s);
        lev.add(level_db(x));
        double e = 0.0, t = 0.0;
        for (size_t i = 0; i < x.size(); ++i) e += double(x[i]) * x[i], t += double(i) * double(x[i]) * x[i];
        centre.add(t / e / (0.35 * 48000.0));
    }
    expect_range("swing level spread (dB)", lev.sd(), 1.0, 3.5);
    expect_range("energy centre", centre.mean(), 0.54, 0.68);
}

// ---- blasts -----------------------------------------------------------------

TEST(shots_differ_like_recorded_ones) {
    for (const char* kind : {"gunshot", "explosion"}) {
        std::vector<Signal> shots;
        Stats lev;
        std::vector<Stats> shape(8);
        for (uint64_t seed = 1; seed <= 24; ++seed) {
            Spec s{"sf.physics.blast", std::string(R"({"rumble_db": -80, "debris": 0, "kind": ")") + kind + "\"}", 0.35};
            s.seed = seed;
            s.triggers = {0};
            shots.push_back(run(s));
            lev.add(level_db(shots.back()));
            const auto p = power(shots.back());
            std::vector<double> b;
            double mean = 0.0;
            for (int k = 0; k < 8; ++k) {
                const double lo = 60.0 * std::pow(2.0, k);
                b.push_back(band_db(p, 48000, lo, 2.0 * lo));
                mean += b.back() / 8.0;
            }
            for (size_t k = 0; k < 8; ++k) shape[k].add(b[k] - mean);
        }
        double spread = 0.0, corr = 0.0;
        for (const auto& st : shape) spread += st.sd() / 8.0;
        for (size_t k = 1; k < shots.size(); ++k) corr += max_xcorr(shots[k - 1], shots[k], 60) / double(shots.size() - 1);
        expect_range(std::string(kind) + " level spread (dB)", lev.sd(), 0.7, 2.5);
        expect_range(std::string(kind) + " spectral spread (dB)", spread, 0.5, 3.5);
        expect_range(std::string(kind) + " correlation", corr, 0.5, 0.97);
        std::fprintf(stderr, "    %s: level sd %.2f dB, octave shape sd %.2f dB, correlation %.3f\n", kind, lev.sd(), spread, corr);
        // Three shots in one take differ too; variation 0 repeats exactly.
        for (const char* var : {"1", "0"}) {
            Spec s{"sf.physics.blast", std::string(R"({"rumble_db": -80, "debris": 0, "variation": )") + var + R"(, "kind": ")" + kind + "\"}", 3.0};
            s.triggers = {0, 48000, 96000};
            const Signal x = run(s);
            double diff = 0.0, peak = 0.0;
            for (size_t i = 0; i < 16000; ++i) {
                diff = std::max(diff, std::fabs(double(x[i]) - x[i + 48000]));
                peak = std::max(peak, std::fabs(double(x[i])));
            }
            if (var[0] == '1') CHECK(diff > 0.05 * peak);
            else CHECK(diff < 1e-4 * peak);
        }
    }
}

TEST(bullet_crack_leads_by_geometry) {
    // x = sqrt(D^2 - m^2); lead = D/c - x/V - m sqrt(1/c^2 - 1/V^2).
    for (const auto& [dist, miss, speed] : {std::tuple{100.0, 5.0, 800.0}, std::tuple{300.0, 20.0, 700.0}, std::tuple{50.0, 2.0, 450.0}}) {
        Spec s{"sf.physics.blast", R"({"kind": "gunshot", "crack_db": 12, "rumble_db": -80, "ground_reflect": 0, "reflections": 0, "variation": 0,
            "distance_m": )" + std::to_string(dist) + R"(, "miss_m": )" + std::to_string(miss) + R"(, "bullet_mps": )" + std::to_string(speed) + "}", 1.0};
        s.triggers = {0};
        const Signal x = run(s);
        const double lead = dist / 343.0 - std::sqrt(dist * dist - miss * miss) / speed -
                            miss * std::sqrt(1.0 / (343.0 * 343.0) - 1.0 / (speed * speed));
        const auto split = static_cast<size_t>(lead * 48000.0) - 48;
        double before = 0.0, blast = 0.0;
        for (size_t i = split - 200; i < split; ++i) before = std::max(before, std::fabs(double(x[i])));
        size_t at = 0;
        for (size_t i = split; i < split + 480; ++i) {
            if (std::fabs(x[i]) > blast) blast = std::fabs(x[i]), at = i;
        }
        CHECK(blast > 10.0 * before);
        expect_near("muzzle blast after the crack (ms)", double(at) / 48.0, lead * 1000.0, 0.4);
    }
}

TEST(debris_falls_off_with_distance_and_energy) {
    auto late = [&](const char* where) {   // after the blast has passed
        double p = 0.0;
        for (uint64_t seed = 1; seed <= 6; ++seed) {
            Spec s{"sf.physics.blast", std::string(R"({"kind": "explosion", "rumble_db": -80, "reflections": 0, "debris": 200, )") + where + "}", 3.0};
            s.seed = seed;
            s.triggers = {0};
            const Signal x = run(s);
            p += std::pow(rms(x, 24000, x.size()), 2.0);
        }
        return 10.0 * std::log10(p);
    };
    const double near = late(R"("energy_kg": 1, "distance_m": 30)");
    // 1/r = -20 dB per decade, plus the air absorption of the crackle.
    const double far = late(R"("energy_kg": 1, "distance_m": 300)");
    CHECK(far < near - 20.0);
    CHECK(far > near - 45.0);
    expect_near("1000x charge (cube root = 10x)", late(R"("energy_kg": 1000, "distance_m": 300)") - far, 20.0, 1.0);
}

// ---- pass-by ----------------------------------------------------------------

TEST(pass_by_starts_without_a_gap) {
    Spec s{"sf.effect.motion", R"({"speed_mps": 25, "closest_m": 6, "pass_time_s": 2.2, "air": 0})", 4.0};
    s.source = "sf.source.sine";
    s.source_params = R"({"frequency_hz": 1000, "gain": 0.5})";
    s.channels = 2;
    auto a = render(project(s));
    std::vector<double> env;
    for (size_t i = 0; i + 480 <= 24000; i += 480) env.push_back(std::hypot(rms(a.channels[0], i, i + 480), rms(a.channels[1], i, i + 480)));
    // 10 ms frames of the first half second: never silent, never a jump
    // (a splice of two unrelated phases may dip or swell for one fade).
    int jumps = 0;
    for (size_t k = 1; k < env.size(); ++k) {
        CHECK(env[k] > 0.25 * env.back());
        CHECK(env[k] < 2.0 * env.back());
        jumps += std::fabs(db(env[k] / env[k - 1])) > 3.0;
    }
    CHECK(jumps <= 6);
    // Doppler shift is right from the start: 1000 / (1 - 25 cos / 343) = 1078.
    auto pitch = [&](size_t from, size_t to) {
        int n = 0;
        const auto& x = a.channels[0];
        for (size_t i = from + 1; i < to; ++i) n += x[i - 1] < 0.0f && x[i] >= 0.0f;
        return n * 48000.0 / double(to - from);
    };
    expect_near("pitch during start-up", pitch(1440, 6240), 1078.0, 15.0);
    expect_near("pitch afterwards", pitch(19200, 24000), 1077.0, 15.0);
    expect_near("pitch when leaving", pitch(168000, 187200), 933.0, 10.0);
    // running = 0: silence until t = r(t) / c, i.e. 150.4 ms = frame 7219 (r0 = 55.3 m, approaching).
    s.params = R"({"speed_mps": 25, "closest_m": 6, "pass_time_s": 2.2, "air": 0, "running": 0})";
    auto b = render(project(s));
    CHECK_EQ(rms(b.channels[0], 0, 7200), 0.0);
    CHECK(rms(b.channels[0], 7240, 7720) > 0.0);
    // Once the true delay is reached both are identical.
    double diff = 0.0;
    for (size_t i = 96000; i < 192000; ++i) diff = std::max(diff, std::fabs(double(a.channels[0][i]) - b.channels[0][i]));
    CHECK(diff < 1e-6);
}

// ---- sample rate ------------------------------------------------------------

TEST(levels_do_not_depend_on_the_sample_rate) {
    struct Case {
        const char *type, *params;
        bool trigger = false;
        const char* source = "";
    };
    const Case cases[] = {
        {"sf.physics.liquid", R"({"pattern": "stream", "rate": 0, "hiss_db": 0})"},
        {"sf.physics.liquid", R"({"pattern": "stream", "rate": 4000, "radius_min_mm": 1.5, "radius_max_mm": 3, "hiss_db": -80, "unsteady_db": 0})"},
        {"sf.physics.liquid", R"({"pattern": "rain", "rate": 3000, "impact_db": 0, "bubble_probability": 0, "unsteady_db": 0})"},
        {"sf.physics.aero", R"({"pattern": "flow", "unsteady_db": 0})"},
        {"sf.physics.aero", R"({"pattern": "fan", "rpm": 1400, "tone_db": -60, "wake_db": 0, "unsteady_db": 0})"},
        {"sf.physics.aero", R"({"pattern": "cavity", "speed": 6, "wake_db": -80, "unsteady_db": 0})"},
        {"sf.physics.aero", R"({"pattern": "cavity", "speed": 6, "tone_db": -60, "wake_db": 0, "unsteady_db": 0})"},
        {"sf.physics.aero", R"({"pattern": "swing", "swing_ms": 3000, "swing_variation": 0, "unsteady_db": 0})", true},
        {"sf.physics.blast", R"({"kind": "explosion", "distance_m": 200, "rumble_db": 20, "rumble_s": 20, "debris": 0, "variation": 0})", true},
        {"sf.physics.blast", R"({"kind": "gunshot", "distance_m": 60, "rumble_db": -80, "variation": 0})", true},
        {"sf.physics.engine", R"({"rpm": 3000, "irregularity": 0, "hunting_pct": 0, "unsteady_db": 0})"},
        {"sf.physics.engine", R"({"rpm": 3000, "intake_db": 12, "mech_db": 12, "irregularity": 0, "hunting_pct": 0, "unsteady_db": 0})"},
        {"sf.physics.engine", R"({"kind": "electric", "rpm": 6000, "whine_db": -60, "mech_db": 0, "intake_db": 0, "hunting_pct": 0, "unsteady_db": 0})"},
        {"sf.source.texture", R"({"mod_depth_db": 0, "drift": 0, "grain_density": 0})"},
        {"sf.source.texture", R"({"mod_depth_db": 0, "drift": 0, "grain_density": 5000, "grain_db": 10})"},
        {"sf.source.tone", R"({"waveform": "buzz", "noise": 1, "mains_wander": 0})"},
        {"sf.source.wind", R"({"gustiness": 0, "turbulence_db": 0, "whistle": 0})"},
        {"sf.source.wind", R"({"gustiness": 0, "turbulence_db": 0, "whistle": 1})"},
        {"sf.source.wind", R"({"gustiness": 0, "turbulence_db": 0, "spectrum": "turbulence", "whistle": 0})"},
        {"sf.source.crackle", R"({"density_hz": 200, "burst_db": 0, "size_ms": 3})"},
        {"sf.source.noise", R"({"color": "white"})"},
        {"sf.source.noise", R"({"color": "pink"})"},
        {"sf.source.noise", R"({"color": "brown"})"},
        {"sf.effect.recorder", R"({"noise_db": -20, "noise_color": "white", "highcut_hz": 8000})", false, "sf.source.sine"},
        {"sf.effect.recorder", R"({"noise_db": -20, "noise_color": "pink", "highcut_hz": 8000})", false, "sf.source.sine"},
        {"sf.effect.recorder", R"({"noise_db": -20, "noise_color": "brown", "highcut_hz": 8000})", false, "sf.source.sine"},
    };
    for (const auto& c : cases) {
        double lev[2] = {0.0, 0.0};
        for (int k = 0; k < 2; ++k) {
            double p = 0.0;
            for (uint64_t seed = 1; seed <= 8; ++seed) {
                Spec s{c.type, c.params, 2.0 * 65536.0 / 48000.0, k == 0 ? 48000 : 96000};
                s.seed = c.trigger && std::string(c.type) == "sf.physics.blast" ? 1 : seed;   // same echoes
                if (c.trigger) s.triggers = {std::string(c.type) == "sf.physics.blast" ? s.sr : 0};
                s.source = c.source;
                s.source_params = R"({"gain": 0})";
                p += std::pow(10.0, band_db(power(run(s)), s.sr, 40.0, 16000.0) / 10.0);
            }
            lev[k] = 10.0 * std::log10(p);
        }
        expect_near(std::string(c.type) + " " + c.params + " 96k vs 48k (dB)", lev[1] - lev[0], 0.0, 0.5);
    }
}

TEST(friction_drives_a_resonator_equally_at_every_sample_rate) {
    for (const char* grain : {"0", "1"}) {
        double lev[2] = {0.0, 0.0};
        for (int k = 0; k < 2; ++k) {
            for (uint64_t seed = 1; seed <= 6; ++seed) {
                Spec s{"sf.resonator.modal", R"({"fundamental_hz": 500, "decay_s": 0.05, "mode_count": 6})", 4.0, k == 0 ? 48000 : 96000};
                s.seed = seed;
                s.source = "sf.excitation.friction";
                s.source_params = std::string(R"({"grain": )") + grain + "}";
                // The resonator's input port has another name.
                auto p = project(s);
                p.connections[0].to.port = "excitation_in";
                const Signal x = render(p).channels[0];
                lev[k] += level_db(x) / 6.0;
            }
        }
        expect_near(std::string("friction -> resonator, grain ") + grain, lev[1] - lev[0], 0.0, 0.5);
    }
}

// ---- robustness -------------------------------------------------------------

TEST(source_nodes_stay_bounded_over_the_whole_parameter_space) {
    Random rng(20261224);
    double worst = 0.0;
    for (const auto& type : kOwnTypes) {
        const NodeDescriptor* d = default_registry().find(type, 1);
        REQUIRE(d != nullptr);
        bool trigger = false, effect = false;
        for (const auto& p : d->ports) {
            trigger |= p.id == "trigger";
            effect |= p.id == "audio_in";
        }
        for (int round = 0; round < 90; ++round) {
            std::string params;
            for (const auto& p : d->parameters) {
                std::string value;
                const double u = rng.next_unit();
                if (!p.enum_values.empty()) {
                    value = "\"" + p.enum_values[static_cast<size_t>(rng.next_unit() * double(p.enum_values.size()))] + "\"";
                } else {
                    double v = round % 3 == 0 ? (u < 0.5 ? p.min_value : p.max_value)                 // corners
                             : round % 3 == 1 ? p.min_value + (p.max_value - p.min_value) * u          // anywhere
                                              : (u < 0.7 ? p.default_value : u < 0.85 ? p.min_value : p.max_value);
                    if (p.type == ParameterType::Int) v = std::round(v);
                    value = std::to_string(v);
                    if (p.type == ParameterType::Int) value = std::to_string(static_cast<int64_t>(v));
                }
                params += (params.empty() ? "" : ", ") + ("\"" + p.id + "\": " + value);
            }
            const int rates[] = {48000, 44100, 8000, 96000};
            Spec s{type, "{" + params + "}", 0.35, rates[static_cast<size_t>(rng.next_unit() * 4.0)]};
            s.seed = rng.next_u64() % 1000;
            if (trigger) s.triggers = {0, s.sr / 10, s.sr / 8};
            if (effect) {
                s.source = "sf.source.noise";
                s.source_params = R"({"gain": 0.5})";
            }
            if (type == "sf.effect.motion") s.channels = 2;
            const auto a = render(project(s));
            worst = std::max(worst, double(a.stats.peak));
            if (a.stats.non_finite != 0 || !(a.stats.peak <= 64.5f)) {
                sf_test::report(__FILE__, __LINE__, type + " peak " + std::to_string(a.stats.peak) + " non-finite " +
                                                        std::to_string(a.stats.non_finite) + " fs " + std::to_string(s.sr) + " {" + params + "}");
            }
        }
    }
    std::fprintf(stderr, "    worst peak %.1f\n", worst);
}

TEST(sources_are_block_independent_and_seeded) {
    const std::vector<Spec> cases = {
        {"sf.physics.liquid", R"({"pattern": "pour", "rate": 900, "vessel_hz": 250, "hiss_db": -20, "unsteady_db": 4})", 0.4},
        {"sf.physics.liquid", R"({"pattern": "rain", "rate": 300, "drop_variation": 2})", 0.4},
        {"sf.physics.liquid", R"({"pattern": "splash", "splash_count": 300})", 0.4, 48000, 1, {100}},
        {"sf.physics.aero", R"({"pattern": "swing", "unsteady_db": 3})", 0.4, 48000, 1, {0, 9000}},
        {"sf.physics.aero", R"({"pattern": "flow", "unsteady_db": 3})", 0.4},
        {"sf.physics.aero", R"({"pattern": "cavity", "speed": 14})", 0.4},
        {"sf.physics.aero", R"({"pattern": "fan", "asymmetry": 1})", 0.4},
        {"sf.physics.blast", R"({"kind": "gunshot", "crack_db": 0, "reflections": 12})", 0.4, 48000, 1, {77, 6000}},
        {"sf.physics.blast", R"({"kind": "explosion", "debris": 300})", 0.4, 48000, 1, {77}},
        {"sf.physics.engine", R"({"rpm": 2400, "misfire": 0.1})", 0.4},
        {"sf.physics.engine", R"({"kind": "electric", "rpm": 5000})", 0.4},
        {"sf.source.texture", R"({"grain_density": 300, "drift": 1})", 0.4},
        {"sf.source.tone", R"({"waveform": "buzz", "noise": 1})", 0.4},
        {"sf.source.wind", "{}", 0.4},
        {"sf.source.crackle", R"({"density_hz": 100})", 0.4},
        {"sf.effect.motion", R"({"speed_mps": 90, "pass_time_s": 0.3})", 0.4, 48000, 1, {0, 7001}, "sf.source.wind", "{}", 2},
        {"sf.utility.drift", R"({"flutter_db": 6})", 0.4, 48000, 1, {}, "sf.source.sine"},
        {"sf.effect.recorder", R"({"noise_db": -40, "noise_color": "brown"})", 0.4, 48000, 1, {}, "sf.source.sine"},
    };
    for (const auto& c : cases) {
        const auto p = project(c);
        const auto ref = render(p, 256);
        CHECK(ref.stats.peak > 0.0f);
        CHECK_EQ(max_abs_diff(ref, render(p, 256)), 0.0);
        for (uint32_t block : {1u, 37u, 1024u}) {
            if (max_abs_diff(ref, render(p, block)) != 0.0) {
                sf_test::report(__FILE__, __LINE__, c.type + " differs at block " + std::to_string(block) + ": " + c.params);
            }
        }
        auto other = c;
        other.seed = 2;
        if (max_abs_diff(ref, render(project(other), 256)) < 1e-6) {
            sf_test::report(__FILE__, __LINE__, c.type + " ignores the seed: " + c.params);
        }
    }
}

TEST(changing_the_pattern_leaves_no_trace_of_earlier_sounds) {
    // Filter coefficients are retuned on a coarse sample grid. A pattern change
    // between two grid points used to run on whatever was there before reset().
    struct Case {
        std::string type, params;
        std::vector<float> patterns;
    };
    for (const auto& c : {Case{"sf.physics.aero", R"({"pattern": "cavity"})", {0, 1, 2, 3}},
                          Case{"sf.physics.liquid", R"({"pattern": "pour", "rate": 400, "vessel_hz": 300})", {0, 1, 2, 3, 4, 5}}}) {
        auto r = sf_test::validate(project({c.type, c.params, 1.0}));
        REQUIRE(r.graph.has_value());
        Diagnostics diags;
        auto play = [&](ExecutionPlan& plan, float pattern) {
            Signal x(5 + 4 * 256);
            float* out = x.data();
            plan.process_block(5, &out);
            plan.add_live_parameter(0, 0, pattern);
            for (size_t done = 5; done < x.size(); done += 256) {
                out = x.data() + done;
                plan.process_block(256, &out);
            }
            return x;
        };
        for (float before : c.patterns) {
            for (float after : c.patterns) {
                auto fresh = ExecutionPlan::build(*r.graph, 256, diags), used = ExecutionPlan::build(*r.graph, 256, diags);
                REQUIRE(fresh != nullptr && used != nullptr);
                play(*used, before);
                used->reset();
                if (play(*fresh, after) != play(*used, after)) {
                    sf_test::report(__FILE__, __LINE__, c.type + " pattern " + std::to_string(int(before)) + " still heard in " +
                                                            std::to_string(int(after)) + " after reset");
                }
            }
        }
    }
}

SF_TEST_MAIN()
