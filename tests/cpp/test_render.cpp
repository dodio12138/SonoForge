// Rendering tests: determinism, block-size independence, event boundaries,
// parameter bounds, macro bindings, automation, seeds, WAV output.

#include <cstring>
#include <tuple>

#include "test_helpers.hpp"

using namespace sonoforge;
using sf_test::max_abs_diff;
using sf_test::project_from_text;
using sf_test::render;
using sf_test::rms;

namespace {

const std::vector<std::string> kPresets = sf_test::all_project_files(true);

// impact -> modal -> out (mono), one trigger at `frame`.
Project impact_project(uint64_t trigger_frame, const std::string& impact_params = "{}",
                       const std::string& modal_params = "{}", uint64_t seed = 7) {
    return project_from_text(R"({
      "format": "sonoforge.soundgraph", "schema_version": "0.1.0", "engine_min_version": "0.1.0",
      "project_id": "t", "name": "t",
      "audio": {"sample_rate": 48000, "output_channels": 1, "max_block_frames": 256},
      "seed": )" + std::to_string(seed) + R"(,
      "nodes": [
        {"id": "imp", "type": "sf.excitation.impact", "node_version": 1, "parameters": )" + impact_params + R"(},
        {"id": "res", "type": "sf.resonator.modal", "node_version": 1, "parameters": )" + modal_params + R"(},
        {"id": "out", "type": "sf.io.output", "node_version": 1, "parameters": {}}
      ],
      "connections": [
        {"from": {"node": "imp", "port": "audio_out"}, "to": {"node": "res", "port": "excitation_in"}},
        {"from": {"node": "res", "port": "audio_out"}, "to": {"node": "out", "port": "audio_in"}}
      ],
      "events": [{"frame": )" + std::to_string(trigger_frame) + R"(, "target": {"node": "imp", "port": "trigger"},
                  "type": "trigger", "event_id": 1}],
      "render": {"mode": "fixed", "duration_frames": 24000}
    })");
}

bool all_finite(const RenderedAudio& a) {
    for (const auto& ch : a.channels) {
        for (float x : ch) {
            if (!std::isfinite(x)) return false;
        }
    }
    return true;
}

// One physics node -> output (mono). `port` selects audio_out or force_out.
Project physics_project(const std::string& type, const std::string& params, const std::string& port = "audio_out",
                        int frames = 24000, bool trigger = true, const std::string& extra_nodes = "",
                        const std::string& extra_conn = "", const std::string& out_from = "") {
    const std::string from = out_from.empty() ? R"({"node": "obj", "port": ")" + port + R"("})" : out_from;
    return project_from_text(R"({
      "format": "sonoforge.soundgraph", "schema_version": "0.1.0", "engine_min_version": "0.1.0",
      "project_id": "t", "name": "t",
      "audio": {"sample_rate": 48000, "output_channels": 1, "max_block_frames": 256},
      "seed": 5,
      "nodes": [
        {"id": "obj", "type": ")" + type + R"(", "node_version": 1, "parameters": )" + params + R"(},)" + extra_nodes + R"(
        {"id": "out", "type": "sf.io.output", "node_version": 1, "parameters": {}}
      ],
      "connections": [)" + extra_conn + R"({"from": )" + from + R"(, "to": {"node": "out", "port": "audio_in"}}],
      "events": [)" + (trigger ? std::string(R"({"frame": 0, "target": {"node": "obj", "port": "trigger"}, "type": "trigger", "event_id": 1})") : std::string()) + R"(],
      "render": {"mode": "fixed", "duration_frames": )" + std::to_string(frames) + R"(}
    })");
}

// Fraction of energy in the first difference (a crude brightness measure).
double brightness(const std::vector<float>& x, size_t a, size_t b) {
    double e = 0.0, d = 0.0;
    for (size_t i = a + 1; i < b && i < x.size(); ++i) {
        e += double(x[i]) * x[i];
        d += double(x[i] - x[i - 1]) * (x[i] - x[i - 1]);
    }
    return d / (e + 1e-30);
}

// Contact intervals (start frame, length) where |force| exceeds 1 % of its peak.
std::vector<std::pair<size_t, size_t>> contacts(const std::vector<float>& f) {
    float peak = 0.0f;
    for (float v : f) peak = std::max(peak, std::fabs(v));
    std::vector<std::pair<size_t, size_t>> out;
    bool on = false;
    for (size_t i = 0; i < f.size(); ++i) {
        const bool now = std::fabs(f[i]) > 0.01f * peak;
        if (now && !on) out.push_back({i, 0});
        if (now) out.back().second++;
        on = now;
    }
    return out;
}

}  // namespace

TEST(presets_render_without_errors) {
    CHECK(kPresets.size() >= 7);
    for (const auto& f : kPresets) {
        auto audio = render(sf_test::load_preset(f));
        CHECK(audio.frame_count() > 2400);  // > 50 ms (stone/wood are short by design)
        CHECK_EQ(audio.stats.non_finite, 0u);
        CHECK_EQ(audio.stats.clipped, 0u);
        CHECK(audio.stats.peak > 0.05f);
        CHECK(audio.stats.peak < 1.0f);
        CHECK(!audio.stats.hit_max_length);
    }
}

TEST(rendering_is_deterministic) {
    for (const auto& f : kPresets) {
        auto p = sf_test::load_preset(f);
        auto a = render(p);
        auto b = render(p);
        CHECK_EQ(max_abs_diff(a, b), 0.0);
    }
}

TEST(block_size_does_not_change_output) {
    for (const auto& f : kPresets) {
        auto p = sf_test::load_preset(f);
        auto ref = render(p, 256);
        for (uint32_t block : {64u, 128u, 100u, 1u, 1024u}) {
            auto other = render(p, block);
            CHECK_EQ(other.frame_count(), ref.frame_count());
            CHECK(max_abs_diff(ref, other) <= 1e-6);
        }
    }
}

TEST(events_on_block_boundaries_fire_exactly_once) {
    // Time invariance: a trigger at frame F must equal the frame-0 render delayed by F.
    auto ref = render(impact_project(0), 256);
    for (uint64_t f : {255u, 256u, 257u, 511u, 512u}) {
        for (uint32_t block : {64u, 256u}) {
            auto shifted = render(impact_project(f), block);
            const auto& s = shifted.channels[0];
            const auto& r = ref.channels[0];
            bool silent_before = true;
            for (uint64_t i = 0; i < f; ++i) silent_before &= s[i] == 0.0f;
            CHECK(silent_before);
            double diff = 0.0;
            for (uint64_t i = f; i < s.size(); ++i) diff = std::max(diff, std::fabs(double(s[i]) - r[i - f]));
            if (diff > 1e-6) {
                sf_test::report(__FILE__, __LINE__,
                                "trigger at " + std::to_string(f) + " / block " + std::to_string(block) +
                                    " differs from reference by " + std::to_string(diff));
            }
        }
    }
}

TEST(parameter_extremes_stay_finite) {
    const char* impacts[] = {R"({"energy": 0.0})", R"({"energy": 1.0, "contact_ms": 0.1, "brightness": 1.0,
                              "noise_mix": 1.0})",
                             R"({"energy": 1.0, "contact_ms": 50.0, "brightness": 0.0, "noise_mix": 1.0})"};
    const char* modals[] = {
        R"({"fundamental_hz": 20.0, "decay_s": 30.0, "mode_count": 32, "mode_model": "harmonic"})",
        R"({"fundamental_hz": 12000.0, "decay_s": 0.005, "mode_count": 32, "mode_model": "membrane",
            "inharmonicity": 1.0, "high_damping": 1.0, "mode_rolloff": 3.0, "detune_cents": 50.0})",
        R"({"fundamental_hz": 20.0, "decay_s": 0.005, "mode_count": 1, "wet": 0.0})"};
    for (const char* ip : impacts) {
        for (const char* mp : modals) {
            auto audio = render(impact_project(0, ip, mp));
            CHECK(all_finite(audio));
            CHECK_EQ(audio.stats.non_finite, 0u);
            CHECK(audio.stats.peak <= 1.0f);
        }
    }
    // Zero energy: complete silence.
    auto silent = render(impact_project(0, R"({"energy": 0.0})"));
    CHECK_EQ(silent.stats.peak, 0.0f);
}

TEST(macro_binding_changes_output) {
    auto p = sf_test::load_preset("presets/metal_sword_impact.sfgraph.json");
    std::string err;
    REQUIRE(set_macro_from_string(p, "impact_energy", "0.2", &err));
    auto soft = render(p);
    REQUIRE(set_macro_from_string(p, "impact_energy", "0.8", &err));
    auto hard = render(p);
    // Energy scales linearly (both resonator and contact noise paths).
    CHECK(hard.stats.rms > 3.5 * soft.stats.rms);
    CHECK(hard.stats.rms < 4.5 * soft.stats.rms);
}

TEST(size_macro_moves_the_fundamental) {
    // Zero crossings of the decaying ring count roughly scale with the fundamental.
    auto p = sf_test::load_preset("presets/metal_sword_impact.sfgraph.json");
    std::string err;
    auto crossings = [](const RenderedAudio& a) {
        size_t n = 0;
        const auto& x = a.channels[0];
        for (size_t i = 4800; i < std::min<size_t>(x.size(), 24000); ++i) n += (x[i - 1] < 0) != (x[i] < 0);
        return n;
    };
    REQUIRE(set_macro_from_string(p, "object_size", "0.1", &err));
    auto small = render(p, 0, 48000);
    REQUIRE(set_macro_from_string(p, "object_size", "0.9", &err));
    auto large = render(p, 0, 48000);
    CHECK(crossings(small) > 2 * crossings(large));
}

TEST(material_macro_morphs_continuously) {
    auto p = sf_test::load_preset("presets/material_impact.sfgraph.json");
    std::string err;
    // Decay at each stop equals its anchor, and decreases metal -> stone.
    const double anchors[] = {1.6, 1.1, 0.45, 0.18, 0.07};
    double prev_decay = 1e9;
    for (int stop = 0; stop <= 4; ++stop) {
        REQUIRE(set_macro_from_string(p, "material", std::to_string(stop), &err));
        auto r = sf_test::validate(p);
        REQUIRE(r.graph.has_value());
        const auto& res = r.graph->nodes[1];  // "resonator"
        REQUIRE(res.id == "resonator");
        const double decay = res.parameters[*res.descriptor->parameter_index("decay_s")];
        CHECK_NEAR(decay, anchors[stop], 1e-9);
        CHECK(decay < prev_decay);
        prev_decay = decay;
        auto audio = render(p);
        CHECK_EQ(audio.stats.non_finite, 0u);
        CHECK_EQ(audio.stats.clipped, 0u);
        CHECK(audio.stats.peak > 0.05f);
    }
    // Small macro steps give small changes (no jumps, including across stops).
    auto rms_at = [&](double m) {
        REQUIRE(set_macro_from_string(p, "material", std::to_string(m), &err));
        return render(p, 0, 9600).stats.rms;
    };
    double last = rms_at(0.0);
    for (int i = 1; i <= 400; ++i) {
        const double m = i * 0.01;
        const double now = rms_at(m);
        if (std::fabs(now - last) > 0.08 * std::max(now, last)) {
            sf_test::report(__FILE__, __LINE__, "RMS jump near material=" + std::to_string(m));
        }
        last = now;
    }
}

namespace {
// One mechanism node -> out (mono), fixed length.
Project single_node_project(const std::string& type, const std::string& params, uint64_t seed = 3,
                            uint64_t frames = 24000) {
    return project_from_text(R"({
      "format": "sonoforge.soundgraph", "schema_version": "0.1.0", "engine_min_version": "0.1.0",
      "project_id": "m", "name": "m",
      "audio": {"sample_rate": 48000, "output_channels": 1, "max_block_frames": 256},
      "seed": )" + std::to_string(seed) + R"(,
      "nodes": [
        {"id": "src", "type": ")" + type + R"(", "node_version": 1, "parameters": )" + params + R"(},
        {"id": "out", "type": "sf.io.output", "node_version": 1, "parameters": {}}
      ],
      "connections": [{"from": {"node": "src", "port": "audio_out"}, "to": {"node": "out", "port": "audio_in"}}],
      "render": {"mode": "fixed", "duration_frames": )" + std::to_string(frames) + R"(}
    })");
}
}  // namespace

TEST(mechanism_nodes_stay_finite_and_bounded_at_extremes) {
    const std::pair<const char*, std::vector<const char*>> cases[] = {
        {"sf.excitation.friction", {R"({"speed": 1, "pressure": 1, "roughness": 1, "grain": 1, "brightness": 1})",
                                    R"({"speed": 1, "pressure": 1, "roughness": 0, "grain": 0, "brightness": 0})",
                                    R"({"speed": 0.001, "pressure": 1})"}},
        {"sf.source.wind", {R"({"intensity": 1, "gustiness": 1, "gust_rate_hz": 3, "pitch_hz": 6000, "whistle": 1, "brightness": 1})",
                            R"({"intensity": 1, "gustiness": 0, "gust_rate_hz": 0.02, "pitch_hz": 80, "whistle": 0, "brightness": 0})"}},
        {"sf.source.crackle", {R"({"density_hz": 200, "intensity": 1, "size_ms": 30, "brightness": 1})",
                               R"({"density_hz": 0.5, "intensity": 1, "size_ms": 0.3, "brightness": 0})"}},
        {"sf.excitation.periodic", {R"({"rate_hz": 200, "jitter": 1, "accent_every": 1, "swing": 0.5, "energy": 1, "contact_ms": 20, "noise_mix": 1})",
                                    R"({"rate_hz": 0.25, "jitter": 0, "accent_every": 16, "energy": 1, "contact_ms": 0.1})"}},
    };
    for (const auto& [type, params_list] : cases) {
        for (const char* params : params_list) {
            auto audio = render(single_node_project(type, params));
            if (audio.stats.non_finite != 0 || audio.stats.peak > 1.5f) {
                sf_test::report(__FILE__, __LINE__, std::string(type) + " " + params + " peak " +
                                                        std::to_string(audio.stats.peak));
            }
            // Block-size independence for every extreme setting.
            CHECK(max_abs_diff(audio, render(single_node_project(type, params), 100)) <= 1e-6);
        }
    }
}

TEST(mechanism_nodes_are_silent_when_idle_and_vary_with_seed) {
    CHECK_EQ(render(single_node_project("sf.excitation.friction", R"({"speed": 0})")).stats.peak, 0.0f);
    CHECK_EQ(render(single_node_project("sf.excitation.friction", R"({"pressure": 0})")).stats.peak, 0.0f);
    CHECK_EQ(render(single_node_project("sf.source.wind", R"({"intensity": 0})")).stats.peak, 0.0f);
    CHECK_EQ(render(single_node_project("sf.source.crackle", R"({"intensity": 0})")).stats.peak, 0.0f);
    CHECK_EQ(render(single_node_project("sf.excitation.periodic", R"({"energy": 0})")).stats.peak, 0.0f);
    for (const char* type : {"sf.excitation.friction", "sf.source.wind", "sf.source.crackle"}) {
        auto a = render(single_node_project(type, "{}", 1));
        auto b = render(single_node_project(type, "{}", 2));
        CHECK(a.stats.peak > 0.0f);
        CHECK(max_abs_diff(a, b) > 1e-4);
    }
}

TEST(periodic_exciter_hits_at_the_requested_rate) {
    // rate 10 Hz, no jitter/swing, 1 s: exactly 10 pulse onsets at multiples of 4800 frames.
    auto audio = render(single_node_project("sf.excitation.periodic",
                                            R"({"rate_hz": 10, "jitter": 0, "swing": 0, "noise_mix": 0, "contact_ms": 0.5})",
                                            3, 48000));
    const auto& x = audio.channels[0];
    std::vector<size_t> onsets;
    for (size_t i = 0; i < x.size(); ++i) {
        if (x[i] != 0.0f && (i == 0 || x[i - 1] == 0.0f)) onsets.push_back(i);
    }
    REQUIRE(onsets.size() == 10u);
    for (size_t k = 0; k < onsets.size(); ++k) CHECK_EQ(onsets[k], k * 4800);
}

TEST(friction_slip_rate_rises_with_speed) {
    auto clicks = [&](double speed) {
        auto audio = render(single_node_project("sf.excitation.friction",
            R"({"speed": )" + std::to_string(speed) + R"(, "pressure": 1, "grain": 1, "roughness": 0, "brightness": 1})",
            3, 48000));
        size_t n = 0;
        const auto& x = audio.channels[0];
        for (size_t i = 4800; i < x.size(); ++i) n += x[i] > 0.0f && x[i - 1] <= 0.0f;
        return n;
    };
    const size_t slow = clicks(0.2), fast = clicks(0.6);
    CHECK(slow > 5);
    CHECK(fast > 4 * slow);
}

TEST(impact_bounces_follow_restitution) {
    // 2 bounces, first gap 100 ms, restitution 0.5: hits at 0, 4800, 4800 + 2400 frames,
    // with amplitudes 1, 0.5, 0.25 (noise off so the pulse is exact).
    auto audio = render(impact_project(
        0, R"({"contact_ms": 1.0, "energy": 1.0, "noise_mix": 0.0, "bounces": 2, "bounce_gap_ms": 100, "restitution": 0.5})",
        R"({"wet": 0.0})"));
    const auto& x = audio.channels[0];
    std::vector<size_t> onsets;
    std::vector<float> peaks;
    for (size_t i = 0; i < x.size(); ++i) {
        if (x[i] != 0.0f && (i == 0 || x[i - 1] == 0.0f)) onsets.push_back(i);
        if (x[i] != 0.0f && (peaks.size() < onsets.size())) peaks.push_back(0.0f);
        if (!peaks.empty()) peaks.back() = std::max(peaks.back(), x[i]);
    }
    REQUIRE(onsets.size() == 3u);
    CHECK_NEAR(static_cast<double>(onsets[1]), 4800.0, 1.0);
    CHECK_NEAR(static_cast<double>(onsets[2]), 7200.0, 2.0);
    CHECK_NEAR(peaks[1] / peaks[0], 0.5, 1e-3);
    CHECK_NEAR(peaks[2] / peaks[0], 0.25, 1e-3);
}

TEST(room_reverb_is_finite_block_independent_and_decays) {
    auto room_project = [&](const std::string& room) {
        return project_from_text(R"({
          "format": "sonoforge.soundgraph", "schema_version": "0.1.0", "engine_min_version": "0.1.0",
          "project_id": "r", "name": "r",
          "audio": {"sample_rate": 48000, "output_channels": 1, "max_block_frames": 256}, "seed": 1,
          "nodes": [
            {"id": "imp", "type": "sf.excitation.impact", "node_version": 1, "parameters": {"noise_mix": 1.0, "contact_ms": 0.5}},
            {"id": "room", "type": "sf.effect.room", "node_version": 1, "parameters": )" + room + R"(},
            {"id": "out", "type": "sf.io.output", "node_version": 1, "parameters": {}}
          ],
          "connections": [
            {"from": {"node": "imp", "port": "audio_out"}, "to": {"node": "room", "port": "audio_in"}},
            {"from": {"node": "room", "port": "audio_out"}, "to": {"node": "out", "port": "audio_in"}}
          ],
          "events": [{"frame": 0, "target": {"node": "imp", "port": "trigger"}, "type": "trigger"}],
          "render": {"mode": "fixed", "duration_frames": 96000}
        })");
    };
    for (const char* room : {R"({"size": 1, "decay_s": 6, "damping": 0, "early": 1, "mix": 1, "predelay_ms": 60})",
                             R"({"size": 0, "decay_s": 0.1, "damping": 1, "early": 0, "mix": 1, "predelay_ms": 0})"}) {
        auto a = render(room_project(room));
        CHECK_EQ(a.stats.non_finite, 0u);
        CHECK(a.stats.peak < 1.0f);
        CHECK(max_abs_diff(a, render(room_project(room), 100)) <= 1e-6);
    }
    // Longer T60 keeps more energy in the second half second.
    auto short_room = render(room_project(R"({"decay_s": 0.3, "mix": 1})"));
    auto long_room = render(room_project(R"({"decay_s": 2.5, "mix": 1})"));
    CHECK(sf_test::rms(long_room.channels[0], 24000, 48000) > 10.0 * sf_test::rms(short_room.channels[0], 24000, 48000));
    // mix = 0 is the dry signal.
    auto dry = render(room_project(R"({"mix": 0})"));
    CHECK(sf_test::rms(dry.channels[0], 4800, 96000) == 0.0);
}

TEST(bell_mode_model_is_available) {
    auto audio = render(impact_project(0, "{}", R"({"mode_model": "bell", "fundamental_hz": 300, "decay_s": 4, "mode_count": 16})"));
    CHECK(audio.stats.peak > 0.0f);
    CHECK_EQ(audio.stats.non_finite, 0u);
}

namespace {
Project excited_project(const std::string& type, const std::string& port, const std::string& params,
                        bool with_trigger = true) {
    return project_from_text(R"({
      "format": "sonoforge.soundgraph", "schema_version": "0.1.0", "engine_min_version": "0.1.0",
      "project_id": "x", "name": "x",
      "audio": {"sample_rate": 48000, "output_channels": 1, "max_block_frames": 256}, "seed": 4,
      "nodes": [
        {"id": "imp", "type": "sf.excitation.impact", "node_version": 1,
         "parameters": {"contact_ms": 0.1, "energy": 1.0, "noise_mix": 0.0}},
        {"id": "dut", "type": ")" + type + R"(", "node_version": 1, "parameters": )" + params + R"(},
        {"id": "out", "type": "sf.io.output", "node_version": 1, "parameters": {}}
      ],
      "connections": [
        {"from": {"node": "imp", "port": "audio_out"}, "to": {"node": "dut", "port": ")" + port + R"("}},
        {"from": {"node": "dut", "port": "audio_out"}, "to": {"node": "out", "port": "audio_in"}}
      ],
      "events": )" + (with_trigger ? std::string(R"([{"frame": 0, "target": {"node": "imp", "port": "trigger"}, "type": "trigger"}])") : "[]") + R"(,
      "render": {"mode": "fixed", "duration_frames": 48000}
    })");
}

double decay_db_between(const std::vector<float>& x, size_t a, size_t b, size_t win = 2400) {
    return 20.0 * std::log10(sf_test::rms(x, b, b + win) / sf_test::rms(x, a, a + win));
}
}  // namespace

TEST(mode_table_reproduces_frequency_level_and_t60) {
    // One mode at 1000 Hz, T60 0.5 s, 0 dB: unit-area pulse -> amplitude ~1 sinusoid.
    auto audio = render(excited_project("sf.resonator.modes", "excitation_in",
                                        R"({"mode_count": 1, "mode1_hz": 1000, "mode1_t60": 0.5, "mode1_db": 0})"));
    const auto& x = audio.channels[0];
    size_t crossings = 0;
    for (size_t i = 4801; i < 9600; ++i) crossings += (x[i - 1] < 0) != (x[i] < 0);
    CHECK_NEAR(static_cast<double>(crossings), 200.0, 2.0);                 // 1000 Hz over 0.1 s
    CHECK_NEAR(audio.stats.peak, 1.0, 0.02);                                // 0 dB
    CHECK_NEAR(decay_db_between(x, 0, 12000), -30.0, 1.5);                  // 0.25 s of a 0.5 s T60
    // pitch_scale / decay_scale act on every mode; modes above Nyquist are silent.
    auto scaled = render(excited_project("sf.resonator.modes", "excitation_in",
        R"({"mode_count": 1, "mode1_hz": 1000, "mode1_t60": 0.5, "mode1_db": 0, "pitch_scale": 2, "decay_scale": 2})"));
    CHECK_NEAR(decay_db_between(scaled.channels[0], 0, 12000), -15.0, 1.5);
    auto above = render(excited_project("sf.resonator.modes", "excitation_in", R"({"mode_count": 1, "mode1_hz": 20000, "pitch_scale": 2})"));
    CHECK_EQ(above.stats.peak, 0.0f);
}

TEST(noise_bank_follows_excitation_and_band_decay) {
    const char* one_band = R"({"band1k_db": 0, "band1k_ms": 200})";
    auto audio = render(excited_project("sf.filter.noise_bank", "audio_in", one_band));
    CHECK(audio.stats.peak > 0.1f);
    CHECK_NEAR(decay_db_between(audio.channels[0], 0, 4800, 960), -60.0 * 0.1 / 0.2, 4.0);  // 100 ms of a 200 ms T60
    CHECK(max_abs_diff(audio, render(excited_project("sf.filter.noise_bank", "audio_in", one_band), 100)) <= 1e-6);
    // No excitation -> silence (the bank is driven by its input, not free-running).
    CHECK_EQ(render(excited_project("sf.filter.noise_bank", "audio_in", one_band, false)).stats.peak, 0.0f);
    // All bands off by default.
    CHECK_EQ(render(excited_project("sf.filter.noise_bank", "audio_in", "{}")).stats.peak, 0.0f);
}

TEST(stereo_width_sets_side_mid_ratio_and_correlation) {
    auto stereo = [&](double width) {
        return project_from_text(R"({
          "format": "sonoforge.soundgraph", "schema_version": "0.1.0", "engine_min_version": "0.1.0",
          "project_id": "w", "name": "w",
          "audio": {"sample_rate": 48000, "output_channels": 2, "max_block_frames": 256}, "seed": 2,
          "nodes": [
            {"id": "n", "type": "sf.source.noise", "node_version": 1, "parameters": {"gain": 0.3}},
            {"id": "w", "type": "sf.utility.stereo_width", "node_version": 1,
             "parameters": {"width": )" + std::to_string(width) + R"(, "high_boost": 0}},
            {"id": "out", "type": "sf.io.output", "node_version": 1, "parameters": {}}
          ],
          "connections": [
            {"from": {"node": "n", "port": "audio_out"}, "to": {"node": "w", "port": "audio_in"}},
            {"from": {"node": "w", "port": "audio_out"}, "to": {"node": "out", "port": "audio_in"}}
          ],
          "render": {"mode": "fixed", "duration_frames": 48000}
        })");
    };
    for (double w : {0.0, 0.5, 1.0}) {
        auto a = render(stereo(w));
        const auto& l = a.channels[0];
        const auto& r = a.channels[1];
        double ll = 0, rr = 0, lr = 0, mm = 0, ss = 0;
        for (size_t i = 4800; i < l.size(); ++i) {
            ll += double(l[i]) * l[i]; rr += double(r[i]) * r[i]; lr += double(l[i]) * r[i];
            const double m = 0.5 * (l[i] + r[i]), sd = 0.5 * (l[i] - r[i]);
            mm += m * m; ss += sd * sd;
        }
        CHECK_NEAR(std::sqrt(ss / mm), w, 0.05);
        CHECK_NEAR(lr / std::sqrt(ll * rr), (1 - w * w) / (1 + w * w), 0.05);
        CHECK(max_abs_diff(a, render(stereo(w), 100)) <= 1e-6);
    }
}

TEST(mode_table_glide_bends_pitch_after_each_hit) {
    // +200 cents glide with a 50 ms time constant: early zero-crossing rate is
    // higher than late; with glide 0 both match.
    auto crossings = [](const std::vector<float>& x, size_t a, size_t b) {
        size_t n = 0;
        for (size_t i = a + 1; i < b; ++i) n += (x[i - 1] < 0) != (x[i] < 0);
        return n;
    };
    auto glide = render(excited_project("sf.resonator.modes", "excitation_in",
        R"({"mode_count": 1, "mode1_hz": 1000, "mode1_t60": 2, "mode1_db": 0, "glide_cents": 200, "glide_ms": 50})"));
    const size_t early = crossings(glide.channels[0], 0, 2400), late = crossings(glide.channels[0], 24000, 26400);
    // Mean factor over the first 50 ms: 2^((200/1200) * (1 - e^-1)) ~= 1.076 -> ~107.6 crossings.
    CHECK_NEAR(static_cast<double>(early), 107.6, 2.5);
    CHECK_NEAR(static_cast<double>(late), 100.0, 2.0);       // settled at 1000 Hz
    CHECK(max_abs_diff(glide, render(excited_project("sf.resonator.modes", "excitation_in",
        R"({"mode_count": 1, "mode1_hz": 1000, "mode1_t60": 2, "mode1_db": 0, "glide_cents": 200, "glide_ms": 50})"), 100)) <= 1e-6);
}

TEST(bounce_softening_lengthens_lighter_contacts) {
    auto pulse_lengths = [&](double softening) {
        auto audio = render(impact_project(0,
            R"({"contact_ms": 2.0, "energy": 1.0, "noise_mix": 0.0, "bounces": 1, "bounce_gap_ms": 50, "restitution": 0.3,
                "bounce_softening": )" + std::to_string(softening) + "}",
            R"({"wet": 0.0})"));
        std::vector<size_t> lengths;
        size_t run = 0;
        for (float v : audio.channels[0]) {
            if (v != 0.0f) ++run;
            else if (run) { lengths.push_back(run); run = 0; }
        }
        return lengths;
    };
    auto hard = pulse_lengths(0.0), soft = pulse_lengths(1.0);
    REQUIRE(hard.size() == 2u && soft.size() == 2u);
    CHECK_EQ(hard[0], hard[1]);
    CHECK_EQ(soft[0], hard[0]);
    CHECK_NEAR(static_cast<double>(soft[1]) / soft[0], std::pow(0.3, -0.2), 0.03);   // Hertz: (v1/v0)^-1/5
}

namespace {
std::vector<size_t> pulse_onsets(const std::vector<float>& x) {
    std::vector<size_t> on;
    for (size_t i = 0; i < x.size(); ++i) {
        if (x[i] != 0.0f && (i == 0 || x[i - 1] == 0.0f)) on.push_back(i);
    }
    return on;
}

Project chain_project(const std::string& src_type, const std::string& src_params, const std::string& type,
                      const std::string& params) {
    return project_from_text(R"({
      "format": "sonoforge.soundgraph", "schema_version": "0.1.0", "engine_min_version": "0.1.0",
      "project_id": "c", "name": "c",
      "audio": {"sample_rate": 48000, "output_channels": 1, "max_block_frames": 256}, "seed": 5,
      "nodes": [
        {"id": "src", "type": ")" + src_type + R"(", "node_version": 1, "parameters": )" + src_params + R"(},
        {"id": "dut", "type": ")" + type + R"(", "node_version": 1, "parameters": )" + params + R"(},
        {"id": "out", "type": "sf.io.output", "node_version": 1, "parameters": {}}
      ],
      "connections": [
        {"from": {"node": "src", "port": "audio_out"}, "to": {"node": "dut", "port": "audio_in"}},
        {"from": {"node": "dut", "port": "audio_out"}, "to": {"node": "out", "port": "audio_in"}}
      ],
      "render": {"mode": "fixed", "duration_frames": 48000}
    })");
}
}  // namespace

TEST(mode_polarity_removes_the_onset_click_without_changing_energy) {
    // 12 equal modes: all in phase (seed 0) they add up to a spike right after
    // the hit; random signs (seed 1) give a much lower crest, same ring energy.
    std::string modes = R"("mode_count": 12)";
    for (int k = 1; k <= 12; ++k) {
        modes += ", \"mode" + std::to_string(k) + "_hz\": " + std::to_string(650.0 * k + 37.0 * k * k) +
                 ", \"mode" + std::to_string(k) + "_t60\": 1.0, \"mode" + std::to_string(k) + "_db\": 0";
    }
    auto crest = [&](int seed) {
        auto a = render(excited_project("sf.resonator.modes", "excitation_in",
                                        "{" + modes + ", \"polarity_seed\": " + std::to_string(seed) + "}"));
        float head = 0.0f;
        for (size_t i = 0; i < 48; ++i) head = std::max(head, std::fabs(a.channels[0][i]));
        return std::pair<double, double>(head / sf_test::rms(a.channels[0], 2400, 9600), sf_test::rms(a.channels[0], 2400, 24000));
    };
    const auto coherent = crest(0), spread = crest(1);
    std::printf("    crest coherent %.2f, random signs %.2f\n", coherent.first, spread.first);
    CHECK(coherent.first > 1.25 * spread.first);
    CHECK_NEAR(20.0 * std::log10(coherent.second / spread.second), 0.0, 1.5);
    // Same for the parametric resonator (default 0 keeps old presets unchanged).
    auto modal = [&](int seed) {
        return render(excited_project("sf.resonator.modal", "excitation_in",
            R"({"mode_count": 16, "mode_model": "harmonic", "mode_rolloff": 0, "fundamental_hz": 300, "polarity_seed": )" +
            std::to_string(seed) + "}"));
    };
    CHECK(modal(0).stats.peak > 1.2f * modal(7).stats.peak);
}

TEST(mode_bloom_swells_upper_modes_after_the_strike) {
    // Lowest mode inaudible (it only sets the reference); the 8 kHz mode is 4
    // octaves up (full bloom weight): it starts at 0 and reaches ~98% after 4 tau.
    const std::string base = R"("mode_count": 2, "mode1_hz": 500, "mode1_db": -80, "mode2_hz": 8000, "mode2_t60": 5, "mode2_db": 0)";
    auto plain = render(excited_project("sf.resonator.modes", "excitation_in", "{" + base + "}"));
    auto bloom = render(excited_project("sf.resonator.modes", "excitation_in", "{" + base + R"(, "bloom": 1, "bloom_ms": 100})"));
    CHECK(sf_test::rms(bloom.channels[0], 0, 240) < 0.2 * sf_test::rms(plain.channels[0], 0, 240));
    CHECK_NEAR(20.0 * std::log10(sf_test::rms(bloom.channels[0], 19200, 21600) / sf_test::rms(plain.channels[0], 19200, 21600)),
               0.0, 0.5);
    CHECK(max_abs_diff(bloom, render(excited_project("sf.resonator.modes", "excitation_in",
                                                     "{" + base + R"(, "bloom": 1, "bloom_ms": 100})"), 100)) <= 1e-6);
}

TEST(mode_doublets_beat_at_beat_hz) {
    // One 1 kHz mode split into a doublet: the envelope beats at the doublet
    // spacing (4 Hz x 0.5..1.5) -> deep dips; without beating it decays smoothly.
    const std::string base = R"("mode_count": 1, "mode1_hz": 1000, "mode1_t60": 20, "mode1_db": 0)";
    auto env = [&](const std::string& extra) {
        auto a = render(excited_project("sf.resonator.modes", "excitation_in", "{" + base + extra + "}"));
        std::vector<double> e;
        for (size_t i = 0; i + 2400 <= a.channels[0].size(); i += 2400) e.push_back(sf_test::rms(a.channels[0], i, i + 2400));
        return std::pair<double, double>(*std::min_element(e.begin(), e.end()), *std::max_element(e.begin(), e.end()));
    };
    const auto plain = env(""), beat = env(R"(, "beat_hz": 4, "beat_depth": 1)");
    CHECK(plain.first > 0.6 * plain.second);           // T60 20 s: 3 dB over 1 s, no dips
    CHECK(beat.first < 0.3 * beat.second);             // a beat minimum within 1 s
    CHECK_NEAR(beat.second, plain.second, 0.15 * plain.second);   // same level right after the hit
}

TEST(impact_bounce_jitter_and_debris_are_seeded) {
    const char* jittered = R"({"contact_ms": 1.0, "noise_mix": 0.0, "bounces": 3, "bounce_gap_ms": 100, "restitution": 0.5, "bounce_jitter": 1})";
    auto a = render(impact_project(0, jittered, R"({"wet": 0.0})"));
    const auto on = pulse_onsets(a.channels[0]);
    REQUIRE(on.size() == 4u);
    CHECK(on[1] != 4800u);                                           // no longer exactly geometric
    CHECK(on[1] > 2400u && on[1] < 7200u);                          // within +-50 %
    CHECK(max_abs_diff(a, render(impact_project(0, jittered, R"({"wet": 0.0})"))) == 0.0);
    CHECK(max_abs_diff(a, render(impact_project(0, jittered, R"({"wet": 0.0})", 8))) > 1e-4);   // other seed

    const char* debris = R"({"contact_ms": 1.0, "noise_mix": 0.0, "debris": 24, "debris_ms": 300, "debris_energy": 0.3})";
    auto d = render(impact_project(0, debris, R"({"wet": 0.0})"));
    const auto don = pulse_onsets(d.channels[0]);
    CHECK(don.size() >= 12u);                                       // overlapping fragments may merge
    CHECK(don.back() <= 300u * 48u + 48u);
    CHECK(max_abs_diff(d, render(impact_project(0, debris, R"({"wet": 0.0})"), 100)) <= 1e-6);
}

TEST(periodic_cluster_spreads_and_shapes_each_hit) {
    // 4 contacts within 30 ms, rising (+1: 18 dB from first to last), then a gap.
    auto audio = render(single_node_project("sf.excitation.periodic",
        R"({"rate_hz": 2, "jitter": 0, "swing": 0, "noise_mix": 0, "contact_ms": 0.2, "cluster": 4, "cluster_ms": 30,
            "cluster_shape": 1})", 3, 48000));
    const auto& x = audio.channels[0];
    const auto on = pulse_onsets(x);
    REQUIRE(on.size() == 8u);                                        // 2 hits x 4 contacts
    CHECK_EQ(on[0], 0u);
    CHECK_NEAR(static_cast<double>(on[3]), 30.0 * 48.0, 2.0);
    CHECK_EQ(on[4], 24000u);
    auto peak = [&](size_t a) { float p = 0; for (size_t i = a; i < a + 10; ++i) p = std::max(p, x[i]); return p; };
    CHECK(peak(on[3]) > 4.0f * peak(on[0]));
    CHECK(max_abs_diff(audio, render(single_node_project("sf.excitation.periodic",
        R"({"rate_hz": 2, "jitter": 0, "swing": 0, "noise_mix": 0, "contact_ms": 0.2, "cluster": 4, "cluster_ms": 30,
            "cluster_shape": 1})", 3, 48000), 100)) <= 1e-6);
}

TEST(graphic_eq_boosts_its_band_only) {
    auto level = [&](double hz, const std::string& eq) {
        auto a = render(chain_project("sf.source.sine", R"({"frequency_hz": )" + std::to_string(hz) + R"(, "gain": 0.1})",
                                      "sf.filter.graphic_eq", eq));
        return 20.0 * std::log10(sf_test::rms(a.channels[0], 4800, 48000));
    };
    const double flat = level(1000, "{}");
    CHECK_NEAR(level(1000, R"({"eq1k_db": 12})") - flat, 12.0, 0.3);
    CHECK_NEAR(level(1000, R"({"eq1k_db": -12})") - flat, -12.0, 0.3);
    CHECK_NEAR(level(1000, R"({"eq125_db": 12})") - flat, 0.0, 0.5);       // three octaves away
    CHECK_NEAR(level(1000, R"({"gain_db": -6})") - flat, -6.0, 0.05);
    CHECK_NEAR(level(1000, "{}") - level(100, "{}"), 0.0, 0.05);           // flat when all bands are 0
}

TEST(automation_takes_effect_at_target_frames) {
    auto p = project_from_text(R"({
      "format": "sonoforge.soundgraph", "schema_version": "0.1.0", "engine_min_version": "0.1.0",
      "project_id": "t", "name": "t",
      "audio": {"sample_rate": 48000, "output_channels": 1, "max_block_frames": 256},
      "seed": 1,
      "nodes": [
        {"id": "osc", "type": "sf.source.sine", "node_version": 1, "parameters": {"frequency_hz": 1000.0}},
        {"id": "out", "type": "sf.io.output", "node_version": 1, "parameters": {}}
      ],
      "connections": [{"from": {"node": "osc", "port": "audio_out"}, "to": {"node": "out", "port": "audio_in"}}],
      "automation": [{"target": {"node": "osc", "parameter": "gain"}, "interpolation": "step",
                      "points": [{"frame": 0, "value": 0.0}, {"frame": 10000, "value": 0.5}]}],
      "render": {"mode": "fixed", "duration_frames": 20000}
    })");
    for (uint32_t block : {64u, 256u, 300u}) {
        auto audio = render(p, block);
        const auto& x = audio.channels[0];
        bool silent = true;
        for (size_t i = 0; i < 10000; ++i) silent &= x[i] == 0.0f;
        CHECK(silent);
        CHECK(std::fabs(x[10001]) > 0.0f || std::fabs(x[10002]) > 0.0f);
        // Gain smoothing (10 ms = 480 frames) then steady 0.5 amplitude sine.
        CHECK_NEAR(rms(x, 10000 + 960, 20000), 0.5 / std::sqrt(2.0), 0.01);
        // No jump: the first samples after the step stay small.
        CHECK(std::fabs(x[10010]) < 0.02);
    }
    // Linear ramp: midpoint ~ half amplitude.
    p.automation[0].interpolation = "linear";
    auto ramp = render(p);
    CHECK_NEAR(rms(ramp.channels[0], 4800, 5200), 0.24 / std::sqrt(2.0), 0.02);
}

TEST(seed_changes_variant_and_is_reproducible) {
    const char* modal = R"({"detune_cents": 30.0})";
    auto a1 = render(impact_project(0, "{}", modal, 1));
    auto a2 = render(impact_project(0, "{}", modal, 1));
    auto b = render(impact_project(0, "{}", modal, 2));
    CHECK_EQ(max_abs_diff(a1, a2), 0.0);
    CHECK(max_abs_diff(a1, b) > 1e-4);
}

TEST(unrelated_nodes_do_not_change_random_streams) {
    auto base = impact_project(0, R"({"noise_mix": 1.0})", R"({"detune_cents": 20.0})");
    auto with_extra = base;
    NodeInstance extra;
    extra.id = "zz_unrelated";
    extra.type = "sf.source.noise";
    with_extra.nodes.insert(with_extra.nodes.begin(), extra);
    CHECK_EQ(max_abs_diff(render(base), render(with_extra)), 0.0);
}

TEST(mix_sums_inputs_and_disabled_nodes_are_silent) {
    auto text = std::string(R"({
      "format": "sonoforge.soundgraph", "schema_version": "0.1.0", "engine_min_version": "0.1.0",
      "project_id": "t", "name": "t",
      "audio": {"sample_rate": 48000, "output_channels": 1, "max_block_frames": 256},
      "seed": 1,
      "nodes": [
        {"id": "a", "type": "sf.source.sine", "node_version": 1, "parameters": {"frequency_hz": 300.0, "gain": 0.2}},
        {"id": "b", "type": "sf.source.sine", "node_version": 1, "enabled": ENABLED_B,
         "parameters": {"frequency_hz": 300.0, "gain": 0.2}},
        {"id": "mix", "type": "sf.utility.mix", "node_version": 1, "parameters": {"gain_db": 0.0}},
        {"id": "out", "type": "sf.io.output", "node_version": 1, "parameters": {}}
      ],
      "connections": [
        {"from": {"node": "a", "port": "audio_out"}, "to": {"node": "mix", "port": "audio_in"}},
        {"from": {"node": "b", "port": "audio_out"}, "to": {"node": "mix", "port": "audio_in"}},
        {"from": {"node": "mix", "port": "audio_out"}, "to": {"node": "out", "port": "audio_in"}}
      ],
      "render": {"mode": "fixed", "duration_frames": 4800}
    })");
    auto with = [&](const char* enabled) {
        std::string t = text;
        t.replace(t.find("ENABLED_B"), 9, enabled);
        return render(project_from_text(t));
    };
    auto both = with("true");
    auto only_a = with("false");
    CHECK_NEAR(both.stats.peak, 0.4, 1e-3);
    CHECK_NEAR(only_a.stats.peak, 0.2, 1e-3);
}

TEST(tail_detection_ends_after_decay) {
    auto p = sf_test::load_preset("examples/double_hit.sfgraph.json");
    auto audio = render(p);
    CHECK(audio.frame_count() > 9000);    // contains the second hit
    CHECK(audio.frame_count() < 48000);   // ...and stops once decayed
    CHECK(!audio.stats.hit_max_length);
    const auto& x = audio.channels[0];
    CHECK(std::fabs(x.back()) < 1e-4f);
}

TEST(wav_encoding_headers) {
    std::vector<std::vector<float>> ch = {{0.0f, 0.5f, -1.5f, std::nanf("")}, {1.0f, -0.5f, 0.25f, 0.0f}};
    auto pcm16 = encode_wav(ch, 48000, WavSampleFormat::Pcm16);
    REQUIRE(pcm16.size() == 44 + 4 * 2 * 2);
    CHECK(std::memcmp(pcm16.data(), "RIFF", 4) == 0);
    CHECK(std::memcmp(pcm16.data() + 8, "WAVE", 4) == 0);
    auto u32 = [](const std::vector<uint8_t>& b, size_t o) {
        return uint32_t(b[o]) | uint32_t(b[o + 1]) << 8 | uint32_t(b[o + 2]) << 16 | uint32_t(b[o + 3]) << 24;
    };
    auto i16 = [](const std::vector<uint8_t>& b, size_t o) { return int16_t(uint16_t(b[o]) | uint16_t(b[o + 1]) << 8); };
    CHECK_EQ(u32(pcm16, 4), uint32_t(pcm16.size() - 8));
    CHECK_EQ(u32(pcm16, 24), 48000u);
    CHECK_EQ(u32(pcm16, 40), 16u);              // data bytes
    CHECK_EQ(i16(pcm16, 44 + 4 * 2), -32767);   // -1.5 clamped
    CHECK_EQ(i16(pcm16, 44 + 6 * 2), 0);        // NaN -> 0
    auto pcm24 = encode_wav(ch, 48000, WavSampleFormat::Pcm24);
    CHECK_EQ(pcm24.size(), size_t(44 + 4 * 2 * 3));
    auto f32 = encode_wav(ch, 48000, WavSampleFormat::Float32);
    CHECK_EQ(f32.size(), size_t(58 + 4 * 2 * 4));  // fmt(18) + fact chunk
    CHECK_EQ(u32(f32, 4), uint32_t(f32.size() - 8));
}

TEST(physics_impact_harder_hits_are_louder_brighter_and_shorter) {
    const std::string base = R"({"source": "bell", "fundamental_hz": 500, "mode_count": 12, "base_t60": 1.0,
                                 "velocity_jitter": 0, "position_jitter": 0, "contact_ms": 0.6, "click_db": -80, "velocity": )";
    auto soft = render(physics_project("sf.physics.impact", base + "0.2}"));
    auto hard = render(physics_project("sf.physics.impact", base + "3.0}"));
    CHECK(hard.stats.peak > 8.0f * soft.stats.peak);
    CHECK(brightness(hard.channels[0], 0, 960) > 1.15 * brightness(soft.channels[0], 0, 960));
    auto fs = contacts(render(physics_project("sf.physics.impact", base + "0.2}", "force_out")).channels[0]);
    auto fh = contacts(render(physics_project("sf.physics.impact", base + "3.0}", "force_out")).channels[0]);
    REQUIRE(!fs.empty() && !fh.empty());
    CHECK(fh[0].second < fs[0].second);   // Hertz: contact time ~ v^-1/5
    CHECK(all_finite(hard));
}

TEST(physics_impact_bounces_fly_under_gravity) {
    auto f = render(physics_project("sf.physics.impact", R"({"source": "bar", "fundamental_hz": 800, "velocity": 1.0,
        "velocity_jitter": 0, "bounces": 2, "restitution": 0.5, "irregularity": 0, "contact_ms": 0.3})", "force_out", 24000));
    auto c = contacts(f.channels[0]);
    REQUIRE(c.size() >= 3);
    // Second contact after 2 * 0.5 m/s / g = 0.102 s, third 0.051 s later.
    CHECK_NEAR(double(c[1].first - c[0].first) / 48000.0, 0.1019, 0.003);
    CHECK_NEAR(double(c[2].first - c[1].first) / 48000.0, 0.0510, 0.003);
}

TEST(physics_nodes_are_block_size_independent_and_deterministic) {
    const std::vector<std::pair<std::string, std::string>> cases = {
        {"sf.physics.impact", R"({"pattern": "bounce", "bounces": 3, "source": "bell", "fundamental_hz": 700,
                                   "glide_cents": 80, "beat_hz": 2, "noise4k_db": -20, "support_db": -10})"},
        {"sf.physics.impact", R"({"pattern": "crumple", "grains": 60, "grain_ms": 300, "source": "bar"})"},
        {"sf.physics.impact", R"({"pattern": "break", "fragments": 8, "grain_ms": 500, "source": "bell",
                                   "fundamental_hz": 1500, "noise8k_db": -20})"},
        {"sf.physics.impact", R"({"pattern": "periodic", "rate_hz": 9, "cluster": 3, "source": "membrane"})"},
        {"sf.physics.friction", R"({"source": "bar", "fundamental_hz": 300, "speed": 0.4, "pressure": 4,
                                     "noise2k_db": -20, "support_db": -10})"},
        {"sf.physics.friction", R"({"motion": "roll", "source": "membrane", "speed": 0.6, "tip_mm": 8})"},
    };
    for (const auto& [type, params] : cases) {
        auto p = physics_project(type, params, "audio_out", 19200, type == "sf.physics.impact");
        auto ref = render(p, 256);
        CHECK(all_finite(ref));
        CHECK(ref.stats.peak > 1e-4f);
        CHECK_EQ(max_abs_diff(ref, render(p, 256)), 0.0);
        for (uint32_t block : {1u, 64u, 100u}) {
            const double d = max_abs_diff(ref, render(p, block));
            if (d != 0.0) sf_test::report(__FILE__, __LINE__, type + " block " + std::to_string(block) + " differs: " + params.substr(0, 60));
        }
    }
}

TEST(physics_break_adds_fragments_after_the_crack) {
    const std::string obj = R"("source": "bell", "fundamental_hz": 1200, "mode_count": 10, "base_t60": 2.0, "velocity": 2.0)";
    auto whole = render(physics_project("sf.physics.impact", "{" + obj + R"(, "pattern": "bounce"})", "audio_out", 48000));
    auto broken = render(physics_project("sf.physics.impact", "{" + obj + R"(, "pattern": "break", "fragments": 10, "grain_ms": 600})",
                                         "audio_out", 48000));
    // The broken object stops ringing as a whole: less energy late in the
    // second half than the intact object, but fragments keep landing (energy
    // spread over the first half rather than one decay).
    CHECK(rms(broken.channels[0], 36000, 48000) < 0.5 * rms(whole.channels[0], 36000, 48000));
    auto c = contacts(render(physics_project("sf.physics.impact", "{" + obj + R"(, "pattern": "break", "fragments": 10, "grain_ms": 600})",
                                             "force_out", 48000)).channels[0]);
    CHECK(c.size() >= 6);
}

TEST(physics_friction_needs_motion_and_pressure) {
    const std::string obj = R"("source": "bar", "fundamental_hz": 300, "mode_count": 10, "base_t60": 0.5)";
    auto moving = render(physics_project("sf.physics.friction", "{" + obj + R"(, "speed": 0.5, "pressure": 5})", "audio_out", 24000, false));
    auto still = render(physics_project("sf.physics.friction", "{" + obj + R"(, "speed": 0.0, "pressure": 5})", "audio_out", 24000, false));
    auto lifted = render(physics_project("sf.physics.friction", "{" + obj + R"(, "speed": 0.5, "pressure": 0})", "audio_out", 24000, false));
    const double m = rms(moving.channels[0], 12000, 24000);
    CHECK(m > 1e-4);
    CHECK(rms(still.channels[0], 12000, 24000) < 0.05 * m);
    CHECK(rms(lifted.channels[0], 12000, 24000) < 1e-6);
}

TEST(space_floor_image_and_distance) {
    auto make = [&](const std::string& sp) {
        return render(physics_project("sf.excitation.impact", R"({"contact_ms": 0.1, "noise_mix": 0})", "audio_out", 9600, true,
            R"({"id": "sp", "type": "sf.effect.space", "node_version": 1, "parameters": )" + sp + "},",
            R"({"from": {"node": "obj", "port": "audio_out"}, "to": {"node": "sp", "port": "audio_in"}},)",
            R"({"node": "sp", "port": "audio_out"})"));
    };
    const std::string dry = R"("reverb_db": -80, "early_db": -60, "wall_reflect": 0)";
    auto near = make(R"({"distance_m": 0.5, "floor_reflect": 0, )" + dry + "}");
    auto far = make(R"({"distance_m": 1.0, "floor_reflect": 0, )" + dry + "}");
    CHECK_NEAR(far.stats.peak / near.stats.peak, 0.5, 0.03);   // 1/r
    auto floor = make(R"({"distance_m": 0.5, "floor_reflect": 1, "floor_lp_hz": 20000, )" + dry + "}");
    CHECK(rms(floor.channels[0], 0, 4800) > 1.2 * rms(near.channels[0], 0, 4800));   // the image adds energy
}

// Frequency of the strongest FFT bin in [a, b).
double peak_hz(const std::vector<float>& x, size_t a, size_t b) {
    const size_t n = b - a;
    double best = 0.0, best_f = 0.0;
    for (double f = 30.0; f < 6000.0; f *= 1.002) {   // brute-force DFT probe (log grid)
        double re = 0.0, im = 0.0;
        for (size_t i = 0; i < n; ++i) {
            const double ph = 2.0 * 3.14159265358979 * f * double(i) / 48000.0;
            re += x[a + i] * std::cos(ph);
            im += x[a + i] * std::sin(ph);
        }
        const double m = re * re + im * im;
        if (m > best) {
            best = m;
            best_f = f;
        }
    }
    return best_f;
}

TEST(new_mechanism_nodes_are_block_size_independent) {
    const std::vector<std::tuple<std::string, std::string, bool>> cases = {
        {"sf.physics.liquid", R"({"pattern": "pour", "rate": 400, "vessel_hz": 250})", false},
        {"sf.physics.liquid", R"({"pattern": "splash", "splash_count": 80})", true},
        {"sf.physics.liquid", R"({"pattern": "rain", "rate": 120})", false},
        {"sf.physics.aero", R"({"pattern": "swing", "speed": 35})", true},
        {"sf.physics.aero", R"({"pattern": "cavity", "speed": 14})", false},
        {"sf.physics.aero", R"({"pattern": "fan", "rpm": 1800})", false},
        {"sf.physics.blast", R"({"kind": "gunshot", "crack_db": 0})", true},
        {"sf.physics.blast", R"({"kind": "explosion", "energy_kg": 5, "distance_m": 150})", true},
        {"sf.physics.blast", R"({"kind": "thunder", "distance_m": 1500})", true},
        {"sf.physics.engine", R"({"rpm": 2400, "load": 0.6, "misfire": 0.05})", false},
        {"sf.physics.engine", R"({"rpm": 900, "irregularity": 1, "hunting_pct": 4, "pipe_q": 2})", false},
        {"sf.physics.engine", R"({"kind": "electric", "rpm": 5000})", false},
        {"sf.source.texture", R"({"grain_density": 300})", false},
        {"sf.source.tone", R"({"waveform": "buzz", "noise": 0.4})", false},
        {"sf.source.wind", R"({"spectrum": "turbulence", "slope_db_oct": -5, "corner_hz": 700})", false},
        {"sf.physics.impact", R"({"pattern": "periodic", "rate_hz": 6, "source": "bell", "timing_jitter_ms": 20,
                                   "contact_jitter": 0.5, "mode_jitter_cents": 20, "wobble_cents": 15, "rate_wander": 0.3})", false},
        {"sf.physics.impact", R"({"pattern": "bounce", "bounces": 4, "source": "bar", "timing_jitter_ms": 30,
                                   "contact_jitter": 0.4, "mode_jitter_cents": 30, "wobble_cents": 10})", true},
    };
    for (const auto& [type, params, trig] : cases) {
        auto p = physics_project(type, params, "audio_out", 19200, trig);
        auto ref = render(p, 256);
        CHECK(all_finite(ref));
        if (!(ref.stats.peak > 1e-5f)) sf_test::report(__FILE__, __LINE__, type + " silent: " + params);
        for (uint32_t block : {1u, 100u}) {
            if (max_abs_diff(ref, render(p, block)) != 0.0) {
                sf_test::report(__FILE__, __LINE__, type + " block " + std::to_string(block) + " differs: " + params);
            }
        }
    }
}

TEST(new_mechanisms_follow_their_physics) {
    // Minnaert: a 3 mm bubble rings at 3.26 / 0.003 = 1087 Hz.
    auto drip = render(physics_project("sf.physics.liquid", R"({"pattern": "drip", "rate": 0, "radius_min_mm": 3.0,
        "radius_max_mm": 3.0001, "bubble_probability": 1.0, "impact_db": -80, "rise": 0})", "audio_out", 4800));
    CHECK_NEAR(peak_hz(drip.channels[0], 0, 4800), 1087.0, 15.0);
    // Helmholtz: 500 ml bottle, 9 mm neck radius, 30 mm neck -> ~183 Hz.
    auto bottle = render(physics_project("sf.physics.aero", R"({"pattern": "cavity", "speed": 16})", "audio_out", 9600, false));
    CHECK_NEAR(peak_hz(bottle.channels[0], 4800, 9600), 183.0, 6.0);
    // Electric motor whine at rpm / 60 * poles = 3000 / 60 * 6 = 300 Hz.
    auto motor = render(physics_project("sf.physics.engine", R"({"kind": "electric", "rpm": 3000, "poles": 6, "mech_db": -80,
        "intake_db": -80})", "audio_out", 9600, false));
    CHECK_NEAR(peak_hz(motor.channels[0], 4800, 9600), 300.0, 4.0);
    // Blast: a 1000x larger charge has a 10x longer positive phase (cube root) -> much more low-frequency energy.
    auto small = render(physics_project("sf.physics.blast", R"({"kind": "explosion", "energy_kg": 0.01, "rumble_db": -80})",
                                        "audio_out", 9600));
    auto big = render(physics_project("sf.physics.blast", R"({"kind": "explosion", "energy_kg": 10, "rumble_db": -80})",
                                      "audio_out", 9600));
    CHECK(brightness(big.channels[0], 0, 9600) < 0.3 * brightness(small.channels[0], 0, 9600));
}

TEST(recording_chain_rolls_off_highs_and_adds_room_tone) {
    auto chain = [&](const std::string& rec) {
        return render(physics_project("sf.source.noise", R"({"color": "white", "gain": 0.3})", "audio_out", 9600, false,
            R"({"id": "rec", "type": "sf.effect.recorder", "node_version": 1, "parameters": )" + rec + "},",
            R"({"from": {"node": "obj", "port": "audio_out"}, "to": {"node": "rec", "port": "audio_in"}},)",
            R"({"node": "rec", "port": "audio_out"})"));
    };
    auto open = chain(R"({"highcut_hz": 24000})");
    auto dull = chain(R"({"highcut_hz": 2000})");
    CHECK(brightness(dull.channels[0], 0, 9600) < 0.15 * brightness(open.channels[0], 0, 9600));
    // Codec band limit: 48 dB/oct, so well above it almost nothing is left.
    auto codec = chain(R"({"highcut_hz": 24000, "bandlimit_hz": 4000})");
    CHECK(brightness(codec.channels[0], 0, 9600) < 0.12 * brightness(open.channels[0], 0, 9600));
    CHECK(all_finite(codec));
    // Room tone on silence; drift modulates level slowly but keeps it finite.
    auto tone = render(physics_project("sf.source.sine", R"({"frequency_hz": 300, "gain": 0.0})", "audio_out", 9600, false,
        R"({"id": "rec", "type": "sf.effect.recorder", "node_version": 1, "parameters": {"noise_db": -40}},)",
        R"({"from": {"node": "obj", "port": "audio_out"}, "to": {"node": "rec", "port": "audio_in"}},)",
        R"({"node": "rec", "port": "audio_out"})"));
    CHECK(rms(tone.channels[0], 4800, 9600) > 1e-4);
    auto drift = render(physics_project("sf.source.sine", R"({"frequency_hz": 300, "gain": 0.2})", "audio_out", 96000, false,
        R"({"id": "dr", "type": "sf.utility.drift", "node_version": 1, "parameters": {"rate_hz": 2.0, "depth_db": 9}},)",
        R"({"from": {"node": "obj", "port": "audio_out"}, "to": {"node": "dr", "port": "audio_in"}},)",
        R"({"node": "dr", "port": "audio_out"})"));
    double lo = 1e9, hi = 0.0;
    for (size_t a = 0; a + 4800 <= 96000; a += 4800) {
        const double r = rms(drift.channels[0], a, a + 4800);
        lo = std::min(lo, r);
        hi = std::max(hi, r);
    }
    CHECK(hi / lo > 1.5);
    CHECK(all_finite(drift));
}

TEST(third_octave_eq_boosts_its_band_only) {
    auto make = [&](const std::string& eq) {
        return render(physics_project("sf.source.sine", R"({"frequency_hz": 1131.0, "gain": 0.2})", "audio_out", 9600, false,
            R"({"id": "eq", "type": "sf.filter.third_octave_eq", "node_version": 1, "parameters": )" + eq + "},",
            R"({"from": {"node": "obj", "port": "audio_out"}, "to": {"node": "eq", "port": "audio_in"}},)",
            R"({"node": "eq", "port": "audio_out"})"));
    };
    // Band 14 is centred on 50 * 2^(13.5/3) = 1131 Hz, band 20 on 4525 Hz.
    const double flat = rms(make("{}").channels[0], 4800, 9600);
    const double own = rms(make(R"({"band14_db": 12})").channels[0], 4800, 9600);
    const double far = rms(make(R"({"band20_db": 12})").channels[0], 4800, 9600);
    CHECK(own > 2.0 * flat);
    CHECK_NEAR(far / flat, 1.0, 0.05);
}

TEST(registry_descriptors_are_consistent) {
    for (const auto* d : default_registry().all()) {
        CHECK(static_cast<bool>(d->factory));
        for (const auto& p : d->parameters) {
            const bool ok = p.min_value <= p.default_value && p.default_value <= p.max_value;
            if (!ok) sf_test::report(__FILE__, __LINE__, d->type + "." + p.id + " default outside range");
            if (p.rebuild_required && p.automatable) {
                sf_test::report(__FILE__, __LINE__, d->type + "." + p.id + " static but automatable");
            }
        }
    }
}

SF_TEST_MAIN()
