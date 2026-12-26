// Contact and friction physics: energy, convergence, micro-collisions, extreme
// parameters and hit-to-hit variation. The first part drives the contact island
// of dsp/native/physics_core.hpp directly, the second part renders whole nodes.

#include <algorithm>
#include <array>
#include <complex>
#include <map>
#include <memory>

#include "../../dsp/native/physics_core.hpp"
#include "test_helpers.hpp"

using namespace sonoforge;
namespace phys = sonoforge::dsp::physics;
using sf_test::max_abs_diff;
using sf_test::project_from_text;
using sf_test::render;
using sf_test::rms;

namespace {

// ---------------------------------------------------------------- island level
using Island = phys::ContactIsland<64, 8, 3>;
constexpr double kSr = 48000.0;

struct Hit {
    double hammer = 0.05, object = 0.5, contact_ms = 1.0, alpha = 1.5, mu = 0.5, v = 1.0;
    int modes = 16;
    double f1 = 300.0, t60 = 0.5;
    bool support = false;
};

std::unique_ptr<Island> make_island(const Hit& h, double steps = 10.0) {
    auto is = std::make_unique<Island>();
    auto& o = is->obj;
    o.n = h.modes;
    o.mass = h.object;
    for (int k = 0; k < h.modes; ++k) {
        const size_t i = static_cast<size_t>(k);
        o.f[i] = std::min(h.f1 * std::pow(k + 1.0, 1.3), 20000.0);
        o.t60[i] = h.t60;
        o.level[i] = 1.0;
        o.phi[i] = k % 3 == 1 ? -1.0 : 1.0;
    }
    o.compute(kSr);
    o.compute_output(phys::kJRef);
    if (h.support) {
        phys::SupportSpec s;
        s.db = 0;
        s.mass = 2.0;
        phys::build_support(is->sup, s, kSr, phys::kJRef);
        is->sup_on = true;
    }
    is->steps_per_contact = steps;
    return is;
}

void strike(Island& is, int slot, const Hit& h, double accel = 0.0) {
    auto& s = is.strikers[static_cast<size_t>(slot)];
    s.mass = h.hammer;
    s.law = phys::ContactLaw{phys::hc_stiffness(h.contact_ms / 1000.0, h.alpha, h.hammer), h.alpha, h.mu};
    s.v = s.v_in = h.v;
    s.accel = accel;
    s.hold = s.max_life = 1u << 30;
    for (int k = 0; k < is.obj.n; ++k) {
        const size_t i = static_cast<size_t>(k);
        is.shape[static_cast<size_t>(slot)][i] = is.obj.phi[i] * (1.0 + 0.4 * std::sin(1.7 * slot * (k + 1)));
    }
    is.land(slot, h.contact_ms / 1000.0, kSr);
}

std::string describe(const Hit& h) {
    return "m_h " + std::to_string(h.hammer) + " m " + std::to_string(h.object) + " t " + std::to_string(h.contact_ms) +
           " alpha " + std::to_string(h.alpha) + " mu " + std::to_string(h.mu) + " modes " + std::to_string(h.modes);
}

// ------------------------------------------------------------------ node level
Project node(const std::string& type, const std::string& params, const std::vector<int>& triggers = {0},
             int frames = 24000, const std::string& port = "audio_out", int sr = 48000, int seed = 5) {
    std::string ev;
    for (size_t i = 0; i < triggers.size(); ++i) {
        ev += (i ? ", " : "") + std::string(R"({"frame": )") + std::to_string(triggers[i]) +
              R"(, "target": {"node": "obj", "port": "trigger"}, "type": "trigger", "event_id": )" + std::to_string(i + 1) + "}";
    }
    return project_from_text(R"({
      "format": "sonoforge.soundgraph", "schema_version": "0.1.0", "engine_min_version": "0.1.0",
      "project_id": "t", "name": "t",
      "audio": {"sample_rate": )" + std::to_string(sr) + R"(, "output_channels": 1, "max_block_frames": 256},
      "seed": )" + std::to_string(seed) + R"(,
      "nodes": [
        {"id": "obj", "type": ")" + type + R"(", "node_version": 1, "parameters": )" + params + R"(},
        {"id": "out", "type": "sf.io.output", "node_version": 1, "parameters": {}}
      ],
      "connections": [{"from": {"node": "obj", "port": ")" + port + R"("}, "to": {"node": "out", "port": "audio_in"}}],
      "events": [)" + ev + R"(],
      "render": {"mode": "fixed", "duration_frames": )" + std::to_string(frames) + R"(}
    })");
}
Project impact(const std::string& params, const std::vector<int>& triggers = {0}, int frames = 24000,
               const std::string& port = "audio_out", int sr = 48000, int seed = 5) {
    return node("sf.physics.impact", params, triggers, frames, port, sr, seed);
}
Project friction(const std::string& params, int frames = 24000, const std::string& port = "audio_out", int sr = 48000) {
    return node("sf.physics.friction", params, {}, frames, port, sr);
}
// No hit-to-hit variation at all.
const std::string kStill = R"("velocity_jitter": 0, "contact_jitter": 0, "mode_jitter_cents": 0, "timing_jitter_ms": 0,
                              "position_jitter": 0, "noise_jitter_db": 0)";

double db(double x) { return 20.0 * std::log10(x + 1e-30); }
double level_db(const RenderedAudio& a, size_t from = 0, size_t to = ~size_t{0}) { return db(rms(a.channels[0], from, to)); }

// Start frames of the contacts: force > `floor` x peak after at least `gap` frames below.
std::vector<size_t> touches(const std::vector<float>& f, double floor = 1e-3, size_t gap = 1) {
    double peak = 0.0;
    for (float v : f) peak = std::max(peak, std::fabs(double(v)));
    std::vector<size_t> out;
    size_t quiet = gap;
    for (size_t i = 0; i < f.size(); ++i) {
        if (std::fabs(f[i]) > floor * peak) {
            if (quiet >= gap) out.push_back(i);
            quiet = 0;
        } else {
            ++quiet;
        }
    }
    return out;
}

void fft(std::vector<std::complex<double>>& a, bool inverse) {
    const size_t n = a.size();
    for (size_t i = 1, j = 0; i < n; ++i) {
        size_t bit = n >> 1;
        for (; j & bit; bit >>= 1) j ^= bit;
        j ^= bit;
        if (i < j) std::swap(a[i], a[j]);
    }
    for (size_t len = 2; len <= n; len <<= 1) {
        const double ang = (inverse ? 2.0 : -2.0) * dsp::kPi / static_cast<double>(len);
        for (size_t k = 0; k < len / 2; ++k) {
            const std::complex<double> w = std::polar(1.0, ang * static_cast<double>(k));
            for (size_t i = k; i < n; i += len) {
                const auto u = a[i], v = a[i + len / 2] * w;
                a[i] = u + v;
                a[i + len / 2] = u - v;
            }
        }
    }
}

// The hit-to-hit statistics used for the reference recordings: standard
// deviation of the level, mean standard deviation of the third-octave spectrum
// relative to its peak (bands above -40 dB), mean maximum cross-correlation of
// neighbouring hits.
struct Variation {
    double level = 0, shape = 0, xcorr = 0;
};
Variation variation(const std::vector<float>& x, size_t hit) {
    const size_t n = x.size() / hit, m = 65536;
    std::vector<double> level(n);
    std::vector<std::array<double, 24>> third(n);
    std::vector<std::vector<std::complex<double>>> spec(n);
    for (size_t h = 0; h < n; ++h) {
        std::vector<std::complex<double>> s(m);
        double e = 0.0;
        for (size_t i = 0; i < hit; ++i) {
            s[i] = x[h * hit + i];
            e += std::norm(s[i]);
        }
        level[h] = 10.0 * std::log10(e);
        fft(s, false);
        double top = -1e9;
        for (size_t b = 0; b < 24; ++b) {
            const double lo = 60.0 * std::pow(2.0, double(b) / 3.0), hi = lo * std::pow(2.0, 1.0 / 3.0);
            double p = 1e-20;
            for (auto k = static_cast<size_t>(lo * m / 48000.0); k < static_cast<size_t>(hi * m / 48000.0); ++k) p += std::norm(s[k]);
            third[h][b] = 10.0 * std::log10(p);
            top = std::max(top, third[h][b]);
        }
        for (auto& t : third[h]) t -= top;
        spec[h] = std::move(s);
    }
    auto sd = [n](auto get) {
        double a = 0.0, b = 0.0;
        for (size_t h = 0; h < n; ++h) { a += get(h); b += get(h) * get(h); }
        a /= double(n);
        return std::pair{a, std::sqrt(std::max(0.0, b / double(n) - a * a))};
    };
    Variation v;
    v.level = sd([&](size_t h) { return level[h]; }).second;
    int used = 0;
    for (size_t b = 0; b < 24; ++b) {
        const auto [mean, dev] = sd([&](size_t h) { return third[h][b]; });
        if (mean < -40.0) continue;
        v.shape += dev;
        ++used;
    }
    v.shape /= std::max(1, used);
    for (size_t h = 1; h < n; ++h) {
        std::vector<std::complex<double>> c(m);
        for (size_t i = 0; i < m; ++i) c[i] = spec[h][i] * std::conj(spec[h - 1][i]);
        fft(c, true);
        double best = 0.0;
        for (const auto& z : c) best = std::max(best, std::fabs(z.real()));
        v.xcorr += best / double(m) / std::pow(10.0, (level[h] + level[h - 1]) / 20.0) / double(n - 1);
    }
    return v;
}

}  // namespace

// ============================================================================
// Contact island

TEST(contact_never_creates_energy) {
    int cases = 0;
    double worst = -1.0;
    for (double hammer : {0.0005, 0.05, 2.0, 20.0}) {
        for (double object : {0.001, 0.05, 5.0}) {
            for (double ms : {0.01, 0.3, 5.0}) {
                for (double alpha : {1.0, 1.5, 3.3}) {
                    for (int modes : {1, 16, 64}) {
                        Hit h{hammer, object, ms, alpha, cases % 2 ? 0.0 : 0.7, cases % 5 ? 1.0 : 10.0, modes};
                        h.support = cases % 3 == 0;
                        ++cases;
                        auto is = make_island(h);
                        strike(*is, 0, h);
                        const double e0 = is->energy();
                        double prev = e0;
                        for (int i = 0; i < 1500; ++i) {
                            is->tick(kSr);
                            const double e = is->energy();
                            worst = std::max(worst, (e - prev) / e0);
                            if (!(e <= prev + 1e-7 * e0)) {
                                sf_test::report(__FILE__, __LINE__, "energy grows from " + std::to_string(prev / e0) + " to " +
                                                                        std::to_string(e / e0) + ": " + describe(h));
                                break;
                            }
                            prev = e;
                        }
                    }
                }
            }
        }
    }
    std::fprintf(stderr, "    %d combinations, largest gain per sample %.1e of the input\n", cases, worst);
}

TEST(contact_conserves_energy_without_losses) {
    for (double object : {0.002, 0.3}) {
        for (double ms : {0.02, 1.0}) {
            Hit h{0.05, object, ms, 1.5, 0.0, 1.0, 24};
            auto is = make_island(h);
            for (int k = 0; k < h.modes; ++k) is->obj.t60[static_cast<size_t>(k)] = 1e7;   // no modal damping
            is->obj.compute(kSr);
            strike(*is, 0, h);
            const double e0 = is->energy();
            for (int i = 0; i < 2000; ++i) is->tick(kSr);
            CHECK(is->strikers[0].contacts >= 1);
            CHECK_NEAR(is->energy() / e0, 1.0, 1e-5);
        }
    }
}

TEST(several_strikers_share_the_object_without_creating_energy) {
    Hit h{0.05, 0.02, 0.5, 2.0, 0.3, 1.0, 32};
    auto is = make_island(h);
    double in = 0.0, prev = 0.0;
    int together = 0;
    for (int i = 0; i < 3000; ++i) {
        if (i % 20 == 0 && i < 60) {
            const double before = is->energy();
            strike(*is, i / 20, h);
            in += is->energy() - before;
            prev = is->energy();
        }
        is->tick(kSr);
        const double e = is->energy();
        CHECK(e <= prev + 1e-6 * in);
        prev = e;
        int closed = 0;
        for (const auto& s : is->strikers) closed += s.c.d > 0.0;
        together += closed >= 2;
    }
    CHECK(together > 10);   // the case under test did happen
}

TEST(push_adds_only_the_work_it_does) {
    Hit h{0.05, 0.05, 0.3, 1.5, 0.5, 0.5, 16};
    auto is = make_island(h);
    const double a = 50.0;
    strike(*is, 0, h, a);
    const double e0 = is->energy(), x0 = is->strikers[0].x;
    for (int i = 0; i < 5000; ++i) {
        is->tick(kSr);
        const double work = h.hammer * a * (is->strikers[0].x - x0);
        CHECK(is->energy() <= e0 + work + 1e-6 * e0);
    }
    CHECK(is->strikers[0].contacts > 3);   // it keeps coming back
}

TEST(glide_during_a_contact_keeps_the_energy) {
    Hit h{0.05, 0.02, 1.0, 1.5, 0.0, 1.0, 16};
    auto is = make_island(h);
    strike(*is, 0, h);
    strike(*is, 1, h);
    const double e0 = is->energy();
    Random r(3);
    for (int i = 0; i < 2000; ++i) {
        is->tick(kSr);
        if (i % 8 == 0) is->retune(std::pow(2.0, 2.0 * r.next_unit() - 1.0), phys::kJRef, kSr);
        CHECK(is->energy() <= e0 * (1.0 + 1e-6));
    }
}

TEST(contact_time_and_rebound_match_hertz) {
    // Rigid object (no modes), no losses: contact time from the formula, v_out = v_in.
    for (double alpha : {1.5, 2.5}) {
        Hit h{0.1, 1.0, 2.0, alpha, 0.0, 2.0, 0};
        auto is = make_island(h, 40.0);
        strike(*is, 0, h);
        int n = 0;
        while (n < 1000 && !(is->strikers[0].touched && is->strikers[0].c.d <= 0.0)) {
            is->tick(kSr);
            ++n;
        }
        CHECK_NEAR(double(n) / kSr, phys::hc_contact_time(0.002, alpha, 2.0), 1.5 / kSr);
        CHECK_NEAR(is->strikers[0].v_out, 2.0, 1e-4);
    }
}

TEST(contact_converges_with_the_step_length) {
    // Rebound speed and object energy at the default step rule against 16x finer.
    for (const Hit& h : {Hit{0.05, 0.5, 0.3}, Hit{0.02, 0.01, 0.3, 1.5, 0.5, 1.0, 8}, Hit{0.05, 0.04, 1.8, 2.8, 3.0, 1.0, 3, 67.0},
                         Hit{0.3, 0.25, 0.5, 1.5, 0.3, 3.0, 6}}) {
        std::array<double, 3> v{}, e{};
        const std::array<double, 3> steps = {10.0, 20.0, 160.0};
        for (size_t s = 0; s < steps.size(); ++s) {
            auto is = make_island(h, steps[s]);
            strike(*is, 0, h);
            for (int i = 0; i < 480; ++i) is->tick(kSr);
            v[s] = is->strikers[0].v;
            e[s] = is->obj.energy();
        }
        CHECK(std::fabs(v[0] - v[2]) < 0.02 * h.v);
        CHECK(std::fabs(db(std::sqrt(e[0] / e[2]))) < 0.2);
        CHECK(std::fabs(v[1] - v[2]) <= std::fabs(v[0] - v[2]) + 1e-4 * h.v);   // finer is not worse
    }
}

TEST(mode_shapes_have_their_nodes_and_unit_rms) {
    CHECK_NEAR(phys::bar_shape(0, 0.2242), 0.0, 2e-3);   // free-free beam: 0.2242 L
    CHECK_NEAR(phys::bar_shape(1, 0.1321), 0.0, 4e-3);
    CHECK_NEAR(phys::bar_shape(1, 0.5), 0.0, 1e-9);
    CHECK_NEAR(phys::bar_shape(0, 0.0), 2.0, 1e-9);
    for (int k : {0, 1, 5, 20, 31}) {
        double bar = 0.0, disc = 0.0;
        for (int i = 0; i < 2000; ++i) bar += std::pow(phys::bar_shape(k, (i + 0.5) / 2000.0), 2) / 2000.0;
        for (int i = 0; i < 200; ++i) {
            const double r = (i + 0.5) / 200.0;
            for (int a = 0; a < 64; ++a) disc += 2.0 * r * std::pow(phys::membrane_shape(k, r, dsp::kTwoPi * a / 64.0), 2) / 200.0 / 64.0;
        }
        CHECK_NEAR(bar, 1.0, 0.01);
        CHECK_NEAR(disc, 1.0, 0.02);
        CHECK_NEAR(phys::membrane_shape(k, 1.0, 0.0), 0.0, 1e-3);   // clamped rim
    }
}

// ============================================================================
// sf.physics.impact

TEST(light_object_is_hit_again_while_it_swings) {
    // A 9 g object under a 50 g striker: it is thrown ahead, swings back and
    // meets the striker again (the old model removed it after one contact).
    auto f = render(impact("{" + kStill + R"(, "mode_count": 2, "mode1_hz": 600, "mode2_hz": 1700, "object_mass": 0.009,
        "contact_ms": 0.05, "support_db": 0, "support_hz": 540})", {0}, 4800, "force_out"));
    const auto t = touches(f.channels[0], 1e-4);
    std::fprintf(stderr, "    %zu separate touches in 100 ms\n", t.size());
    CHECK(t.size() >= 3);
    CHECK(t.size() < 200);
    // The striker leaves: silence of the force after the hold time.
    CHECK_EQ(rms(f.channels[0], 4000, 4800), 0.0);
}

TEST(micro_collisions_do_not_use_up_bounces) {
    // Heavy object: one contact per landing; light one: several. Both make
    // exactly 1 + 3 landings (landings are > 5 ms apart).
    for (const char* mass : {"5.0", "0.03"}) {
        auto f = render(impact("{" + kStill + R"(, "mode_count": 3, "bounces": 3, "restitution": 0.5, "irregularity": 0, "contact_ms": 0.1,
            "velocity": 2.0, "hold_ms": 5, "object_mass": )" + mass + "}", {0}, 48000, "force_out"));
        const auto t = touches(f.channels[0], 1e-4, 480);
        CHECK_EQ(t.size(), size_t{4});
    }
}

TEST(rebound_speed_comes_from_the_contact) {
    auto gap = [](const char* rest, const char* mu) {
        auto f = render(impact("{" + kStill + R"(, "mode_count": 0, "bounces": 1, "irregularity": 0, "contact_ms": 0.2,
            "restitution": )" + rest + R"(, "dissipation": )" + mu + "}", {0}, 48000, "force_out"));
        const auto t = touches(f.channels[0]);
        return t.size() == 2 ? double(t[1] - t[0]) / 48000.0 * phys::kGravity / 2.0 : -1.0;   // = v_out for v_in = 1
    };
    CHECK_NEAR(gap("1.0", "0"), 1.0, 0.01);     // lossless contact on a rigid object
    const double lossy = gap("1.0", "1.0");
    CHECK(lossy > 0.3 && lossy < 0.75);         // the contact's own losses ...
    CHECK_NEAR(gap("0.95", "1.0"), lossy, 1e-3);   // ... decide while they are below the limit
    CHECK_NEAR(gap("0.3", "1.0"), 0.3, 0.01);   // restitution caps the ratio
}

TEST(cluster_and_bounces_both_happen) {
    auto f = render(impact("{" + kStill + R"(, "cluster": 4, "cluster_ms": 60, "cluster_shape": -0.5, "contact_ms": 5, "bounces": 5,
        "velocity": 2.0, "restitution": 0.7, "irregularity": 0, "object_mass": 5, "hold_ms": 0})", {0}, 96000, "force_out"));
    CHECK_EQ(touches(f.channels[0], 1e-4, 24).size(), size_t{9});   // 4 touches + 5 rebounds
    // Overlapping touches: the rebounds of the main contact survive.
    auto g = render(impact("{" + kStill + R"(, "cluster": 4, "cluster_ms": 6, "cluster_shape": -0.5, "contact_ms": 5, "bounces": 5,
        "velocity": 2.0, "restitution": 0.7, "irregularity": 0, "object_mass": 5, "hold_ms": 0})", {0}, 96000, "force_out"));
    CHECK_EQ(touches(g.channels[0], 1e-4, 480).size(), size_t{6});   // merged touch-down + 5 rebounds
}

TEST(heavier_strikers_are_louder) {
    double prev = -1e9;
    for (const char* m : {"0.005", "0.05", "0.5", "5"}) {
        const double l = level_db(render(impact("{" + kStill + R"(, "object_mass": 5, "hammer_mass": )" + m + "}")));
        std::fprintf(stderr, "    %s kg: %.1f dB\n", m, l);
        CHECK(l > prev + 1.0);
        prev = l;
    }
}

TEST(second_break_is_as_loud_as_the_first) {
    // The same event id gives the same fragments, so every break must sound
    // like the first one. (From the second break on, fragments used to be
    // built from the already damped object: -100 dB.)
    auto p = impact(R"({"pattern": "break", "fragments": 10, "grain_ms": 300, "source": "bell", "fundamental_hz": 1200,
        "mode_count": 10, "base_t60": 0.6, "velocity": 2.0})", {0, 48000, 96000}, 144000);
    for (auto& e : p.events) e.event_id = 7;
    auto a = render(p);
    // Fragments only: from 100 ms after each trigger.
    const double l0 = level_db(a, 4800, 24000), l1 = level_db(a, 52800, 72000), l2 = level_db(a, 100800, 120000);
    std::fprintf(stderr, "    %.1f, %.1f, %.1f dB\n", l0, l1, l2);
    CHECK(l0 > -90.0);
    CHECK_NEAR(l1, l0, 1.5);
    CHECK_NEAR(l2, l0, 1.5);
}

TEST(each_jitter_works_on_its_own) {
    const std::vector<int> hits = {0, 24000, 48000, 72000, 96000, 120000};
    auto with = [&](const std::string& id, const char* value) {
        std::string p = kStill;
        const size_t at = p.find("\"" + id + "\": 0");
        REQUIRE(at != std::string::npos);
        p.replace(at, id.size() + 5, "\"" + id + "\": " + value);
        return variation(render(impact("{" + p + R"(, "source": "bar", "mode_count": 12, "base_t60": 0.3})", hits, 144000)).channels[0], 24000);
    };
    const auto still = with("velocity_jitter", "0");
    const auto hard = with("contact_jitter", "0.6"), detuned = with("mode_jitter_cents", "40");
    std::fprintf(stderr, "    shape sd: none %.2f, contact %.2f; correlation: none %.4f, detuned %.4f\n", still.shape, hard.shape, still.xcorr,
                 detuned.xcorr);
    CHECK(still.shape < 0.05);
    CHECK(still.xcorr > 0.9999);
    CHECK(hard.shape > 0.5);        // softer and harder hits have another spectrum
    CHECK(detuned.xcorr < 0.97);    // detuned modes drift apart
}

TEST(a_push_shortens_the_flight_between_rebounds) {
    // Flight time 2 v / (g + F / m).
    auto gap = [&](const char* push) {
        auto a = render(impact("{" + kStill + R"(, "bounces": 1, "irregularity": 0, "velocity": 1.0, "restitution": 0.5, "object_mass": 5,
            "hammer_mass": 0.05, "contact_ms": 0.5, "hold_ms": 500, "press_n": )" + push + "}", {0}, 24000, "force_out"));
        const auto t = touches(a.channels[0], 1e-3, 24);
        REQUIRE(t.size() >= size_t{2});
        return static_cast<double>(t[1] - t[0]);
    };
    const double free = gap("0"), pushed = gap("0.5");   // 0.5 N on 50 g: g + 10 m/s^2
    std::fprintf(stderr, "    %.1f ms free, %.1f ms pushed\n", free / 48.0, pushed / 48.0);
    CHECK_NEAR(free / pushed, 1.0 + 0.5 / 0.05 / 9.81, 0.1);
}

TEST(zero_modes_is_a_rigid_object) {
    auto silent = render(impact(R"({"mode_count": 0, "click_db": -80})"));
    CHECK_EQ(silent.stats.peak, 0.0f);   // no modes, no modal sound
    CHECK(render(impact(R"({"mode_count": 0, "click_db": -80, "noise2k_db": 0})")).stats.peak > 1e-4f);
    CHECK_EQ(render(friction(R"({"mode_count": 0})")).stats.peak, 0.0f);
    CHECK(render(impact(R"({"mode_count": 0, "click_db": -80, "support_db": 0})")).stats.peak > 1e-4f);
}

TEST(impact_level_does_not_depend_on_the_sample_rate) {
    const std::string p = "{" + kStill + R"(, "source": "bar", "fundamental_hz": 400, "mode_count": 8, "contact_ms": 0.3, "noise1k_db": -10, "noise4k_db": -10})";
    const double a = level_db(render(impact(p, {0}, 24000)));
    const double b = level_db(render(impact(p, {0}, 48000, "audio_out", 96000)));
    CHECK_NEAR(a, b, 0.5);
}

// ------------------------------------------------------------ variation

TEST(default_hits_vary_like_real_ones) {
    // Real knocks and ticks: level 1-2.3 dB, third-octave shape 1.8-2.6 dB,
    // correlation 0.7-0.83. Objects with several audible modes must come near
    // that without any setting; averaged over seeds, 6 hits each.
    std::vector<int> at;
    for (int i = 0; i < 6; ++i) at.push_back(i * 24000);
    const std::map<std::string, std::string> objects = {
        {"table", "{}"},
        {"bar + noise", R"({"source": "bar", "fundamental_hz": 300, "damping_slope": 5, "noise1k_db": -20, "noise2k_db": -20, "noise4k_db": -24})"},
        {"membrane", R"({"source": "membrane", "fundamental_hz": 180, "damping_slope": 4})"},
        {"bell", R"({"source": "bell", "fundamental_hz": 600})"}};
    for (const auto& [name, params] : objects) {
        Variation v;
        const int seeds = 6;
        for (int s = 1; s <= seeds; ++s) {
            const auto one = variation(render(impact(params, at, 144000, "audio_out", 48000, s)).channels[0], 24000);
            v.level += one.level / seeds;
            v.shape += one.shape / seeds;
            v.xcorr += one.xcorr / seeds;
        }
        std::fprintf(stderr, "    %-12s level %.2f dB, shape %.2f dB, correlation %.3f\n", name.c_str(), v.level, v.shape, v.xcorr);
        CHECK(v.level > 0.8 && v.level < 2.6);
        CHECK(v.shape > 1.2 && v.shape < 3.2);
        CHECK(v.xcorr > 0.6 && v.xcorr < 0.98);
    }
}

TEST(explicit_zeros_switch_the_variation_off) {
    auto a = render(impact("{" + kStill + "}", {0, 72000}, 144000)).channels[0];   // T60 0.5 s: the first hit is gone
    double d = 0.0;
    for (size_t i = 0; i < 24000; ++i) d = std::max(d, std::fabs(double(a[i]) - a[i + 72000]));
    CHECK(d < 1e-3 * render(impact("{" + kStill + "}")).stats.peak);
}

TEST(noise_bands_change_level_and_decay_from_hit_to_hit) {
    // Noise only, no other variation: the bands themselves must differ.
    const std::string p = R"({"mode_count": 0, "click_db": -80, "velocity_jitter": 0, "contact_jitter": 0, "timing_jitter_ms": 0,
        "noise500_db": 0, "noise500_ms": 200, "noise4k_db": 0, "noise4k_ms": 200, "noise_jitter_db": )";
    std::vector<int> at;
    for (int i = 0; i < 12; ++i) at.push_back(i * 24000);
    const auto on = variation(render(impact(p + "2}", at, 288000)).channels[0], 24000);
    const auto off = variation(render(impact(p + "0}", at, 288000)).channels[0], 24000);
    std::fprintf(stderr, "    level sd %.2f dB with, %.2f dB without\n", on.level, off.level);
    CHECK(on.level > 1.0);
    CHECK(off.level < 0.8);   // what is left is the random carrier in two narrow bands
}

TEST(every_tick_of_a_mechanism_differs) {
    const std::string p = R"({"pattern": "periodic", "rate_hz": 2, "rate_jitter": 0, "accent_every": 1, "velocity_jitter": 0,
        "contact_jitter": 0, "mode_jitter_cents": 0, "timing_jitter_ms": 0, "source": "bar", "base_t60": 0.1, "position_jitter": )";
    const auto moving = variation(render(impact(p + "1}", {}, 144000)).channels[0], 24000);
    const auto fixed = variation(render(impact(p + "0}", {}, 144000)).channels[0], 24000);
    CHECK(moving.shape > 1.0);
    CHECK(fixed.shape < 0.05);
}

// ------------------------------------------------------------ robustness

TEST(very_short_contacts_have_no_loud_outliers) {
    // 0.01 ms contacts on light objects are where a coarse explicit step put
    // energy in by chance: single hits up to 9 dB (18 dB in one fit) above the rest.
    std::vector<int> at;
    for (int i = 0; i < 32; ++i) at.push_back(i * 12000);
    for (const char* mass : {"0.001", "0.003", "0.01", "0.3"}) {
        for (const char* modes : {"16", "40"}) {
            const auto a = render(impact(R"({"contact_ms": 0.01, "velocity_jitter": 0, "position_jitter": 0.25, "timing_jitter_ms": 0,
                "noise1k_db": -20, "noise4k_db": -20, "object_mass": )" + std::string(mass) + R"(, "mode_count": )" + modes + "}", at, 32 * 12000));
            std::vector<double> l;
            for (size_t i = 0; i < 32; ++i) l.push_back(level_db(a, i * 12000, (i + 1) * 12000));
            std::sort(l.begin(), l.end());
            CHECK(l.back() < l[16] + 3.0);
            CHECK(l.front() > l[16] - 4.0);
        }
    }
}

TEST(pitch_glide_does_not_pump_the_object_up) {
    // Up to 4 octaves of tension modulation: louder than without it by no more
    // than the detuned attack explains (was +100 dB for some settings).
    const std::string p = "{" + kStill + R"(, "velocity": 10, "contact_ms": 20, "object_mass": 0.1, "mode1_hz": 60, "mode_count": 4, "glide_cents": )";
    const double plain = level_db(render(impact(p + "0}")));
    for (const char* g : {"1200}", "-1200}", "300}"}) CHECK(level_db(render(impact(p + g))) < plain + 12.0);
}

TEST(contact_nodes_survive_extreme_parameters) {
    const auto& reg = default_registry();
    int cases = 0;
    double top = 0.0;
    Random rng(2024);
    for (const char* type : {"sf.physics.impact", "sf.physics.friction"}) {
        const NodeDescriptor* d = reg.find(type, 1);
        REQUIRE(d != nullptr);
        for (int c = 0; c < 100; ++c) {
            // Every parameter at an end of its range (or in between, every
            // third case). Even cases keep the output levels, with the gain at
            // -60 dB, so the peak measures the physics below the output guard;
            // odd ones take the levels to their ends as well.
            const bool levels = c % 2 == 1;
            std::string p = levels ? "{" : "{\"gain_db\": -60";
            for (const auto& q : d->parameters) {
                const bool level = q.unit == "dB" || q.id == "tilt_db_oct";
                const bool table = q.id.rfind("mode", 0) == 0 && q.id.size() > 5 && std::isdigit(static_cast<unsigned char>(q.id[4]));
                if ((level && (!levels || q.id == "gain_db")) || (table && rng.next_unit() < 0.7)) continue;
                const double u = rng.next_unit();
                double v = u < 0.5 ? q.min_value : q.max_value;
                if (c % 3 == 0) v = q.display_mapping == "log" ? q.min_value * std::pow(q.max_value / q.min_value, u) : q.min_value + u * (q.max_value - q.min_value);
                if (p.size() > 1) p += ", ";
                p += "\"" + q.id + "\": ";
                if (q.type == ParameterType::Enum) p += "\"" + q.enum_values[static_cast<size_t>(std::lround(v))] + "\"";
                else if (q.type == ParameterType::Float) { std::ostringstream s; s.precision(12); s << v; p += s.str(); }
                else p += std::to_string(std::lround(v));
            }
            p += "}";
            const int sr = std::array<int, 4>{48000, 44100, 8000, 96000}[static_cast<size_t>(c % 4)];
            const bool hit = std::string(type) == "sf.physics.impact";
            auto a = render(node(type, p, hit ? std::vector<int>{0, sr / 10, sr / 8} : std::vector<int>{}, sr / 4, "audio_out", sr));
            ++cases;
            if (!levels) top = std::max(top, 1000.0 * a.stats.peak);
            // 20 kg x 15 m/s against the 0.05 kg m/s reference is 6000 per mode.
            if (a.stats.non_finite != 0 || !(a.stats.peak < (levels ? 10001.0f : 1000.0f))) {
                sf_test::report(__FILE__, __LINE__, std::string(type) + " peak " + std::to_string(a.stats.peak) + ": " + p.substr(0, 1500));
            }
        }
    }
    std::fprintf(stderr, "    %d cases, highest peak %.3g\n", cases, top);
}

TEST(contact_nodes_do_not_depend_on_blocks_and_repeat) {
    const std::vector<std::pair<std::string, std::string>> cases = {
        {"sf.physics.impact", R"({"bounces": 4, "cluster": 5, "cluster_ms": 12, "object_mass": 0.02, "press_n": 5, "glide_cents": 60, "noise2k_db": -10})"},
        {"sf.physics.impact", R"({"pattern": "break", "fragments": 9, "grain_ms": 200, "noise4k_db": -10})"},
        {"sf.physics.impact", R"({"pattern": "periodic", "rate_hz": 90, "object_mass": 0.004, "source": "membrane", "wobble_cents": 5})"},
        {"sf.physics.friction", R"({"source": "membrane", "object_mass": 0.05, "mu_static": 1.2, "noise2k_db": -10, "support_db": 0})"}};
    for (const auto& [type, params] : cases) {
        const auto p = node(type, params, type == "sf.physics.impact" && params.find("periodic") == std::string::npos ? std::vector<int>{100, 9000} : std::vector<int>{}, 24000);
        const auto ref = render(p, 256);
        CHECK(ref.stats.peak > 1e-5f);
        CHECK_EQ(max_abs_diff(ref, render(p, 256)), 0.0);
        for (uint32_t block : {1u, 37u, 4096u}) CHECK_EQ(max_abs_diff(ref, render(p, block)), 0.0);
    }
}

// ============================================================================
// sf.physics.friction

TEST(frictionless_sliding_has_no_friction_force) {
    // Force output = (normal + |friction|) x 1 ms / 0.05 kg m/s; 5 N -> 0.1.
    const std::string p = R"({"pressure": 5, "speed": 0.3, "texture_depth": 1e-8, "friction_noise": 0, "viscous": 0, "mu_dynamic": 0, "mu_static": )";
    auto zero = render(friction(p + "0}", 96000, "force_out"));
    CHECK_NEAR(rms(zero.channels[0], 4800, 9600), 0.1, 0.01);
    CHECK_NEAR(rms(zero.channels[0], 91200, 96000), 0.1, 0.01);   // no growth (was 49 kN)
    // Static friction only: far above the Stribeck speed it is gone as well.
    CHECK_NEAR(rms(render(friction(p + "0.6}", 48000, "force_out")).channels[0], 24000, 48000), 0.1, 0.01);
}

TEST(friction_force_follows_coulomb) {
    auto f = render(friction(R"({"pressure": 5, "speed": 0.5, "texture_depth": 1e-8, "friction_noise": 0, "viscous": 0,
        "mu_static": 0.6, "mu_dynamic": 0.4})", 48000, "force_out"));
    CHECK_NEAR(rms(f.channels[0], 24000, 48000), 0.1 * 1.4, 0.01);   // N + mu_d N
}

TEST(friction_level_does_not_depend_on_rate_or_oversampling) {
    auto level = [](int sr, int os) {
        return level_db(render(friction(R"({"source": "bar", "fundamental_hz": 300, "mode_count": 12, "damping_slope": 5, "speed": 0.3,
            "pressure": 5, "friction_noise": 2, "texture_depth": 1e-7, "mu_static": 0.4, "mu_dynamic": 0.35, "oversample": )" + std::to_string(os) + "}",
                                        2 * sr, "audio_out", sr)), static_cast<size_t>(sr / 2));
    };
    const double ref = level(48000, 4);
    std::string line = "    " + std::to_string(ref);
    for (auto [sr, os] : {std::pair{48000, 2}, std::pair{48000, 8}, std::pair{96000, 4}, std::pair{96000, 8}, std::pair{44100, 4}}) {
        const double l = level(sr, os);
        line += ", " + std::to_string(l);
        CHECK_NEAR(l, ref, 1.0);
    }
    std::fprintf(stderr, "%s dB\n", line.c_str());
}

SF_TEST_MAIN()
