// Faust back-end tests (built only with SONOFORGE_WITH_FAUST=ON).
// The Faust reference implementations must agree with the native nodes.

#include "test_helpers.hpp"

using namespace sonoforge;
using sf_test::max_abs_diff;
using sf_test::project_from_text;
using sf_test::render;

namespace {

std::string graph(const std::string& exciter_type, const std::string& exciter_params,
                  const std::string& resonator_type, const std::string& resonator_params,
                  uint64_t trigger_frame = 0, uint64_t frames = 24000) {
    return R"({
      "format": "sonoforge.soundgraph", "schema_version": "0.1.0", "engine_min_version": "0.1.0",
      "project_id": "t", "name": "t",
      "audio": {"sample_rate": 48000, "output_channels": 1, "max_block_frames": 256},
      "seed": 3,
      "nodes": [
        {"id": "imp", "type": ")" + exciter_type + R"(", "node_version": 1, "parameters": )" + exciter_params + R"(},
        {"id": "res", "type": ")" + resonator_type + R"(", "node_version": 1, "parameters": )" + resonator_params + R"(},
        {"id": "out", "type": "sf.io.output", "node_version": 1, "parameters": {}}
      ],
      "connections": [
        {"from": {"node": "imp", "port": "audio_out"}, "to": {"node": "res", "port": "excitation_in"}},
        {"from": {"node": "res", "port": "audio_out"}, "to": {"node": "out", "port": "audio_in"}}
      ],
      "events": [{"frame": )" + std::to_string(trigger_frame) + R"(, "target": {"node": "imp", "port": "trigger"},
                  "type": "trigger", "event_id": 1}],
      "render": {"mode": "fixed", "duration_frames": )" + std::to_string(frames) + R"(}
    })";
}

const char* kNativeModal = R"({"fundamental_hz": 420.0, "decay_s": 0.75, "mode_count": 8, "mode_model": "bar",
                               "inharmonicity": 0.0, "high_damping": 0.5, "mode_rolloff": 0.5,
                               "detune_cents": 0.0, "wet": 1.0})";
const char* kFaustModal = R"({"fundamental_hz": 420.0, "decay_s": 0.75, "high_damping": 0.5, "mode_rolloff": 0.5})";

}  // namespace

TEST(faust_nodes_are_registered_from_ui_metadata) {
    const auto& reg = default_registry();
    for (const char* t : {"sf.faust.impact", "sf.faust.modal8", "sf.faust.noise", "sf.faust.resonlp"}) {
        const NodeDescriptor* d = reg.find(t, 1);
        REQUIRE(d != nullptr);
        CHECK_EQ(d->backend, std::string("faust"));
        CHECK(d->find_port("audio_out") != nullptr);
    }
    const NodeDescriptor* imp = reg.find("sf.faust.impact", 1);
    REQUIRE(imp->find_port("trigger") != nullptr);
    CHECK(imp->find_port("trigger")->kind == PortKind::Event);
    CHECK(imp->parameter_index("contact_ms").has_value());
    CHECK(imp->parameter_index("energy").has_value());
    const NodeDescriptor* modal = reg.find("sf.faust.modal8", 1);
    CHECK(modal->find_port("excitation_in") != nullptr);
    CHECK_EQ(modal->category, std::string("resonator"));
    CHECK(reg.find("sf.faust.resonlp", 1)->find_port("audio_in") != nullptr);
}

TEST(faust_impact_matches_native_pulse) {
    // noise_mix = 0: the native exciter emits the same half-sine unit-area pulse.
    auto native = render(project_from_text(
        graph("sf.excitation.impact", R"({"contact_ms": 8.0, "energy": 0.7, "noise_mix": 0.0})",
              "sf.resonator.modal", R"({"wet": 0.0})", 100, 2000)));
    auto faust = render(project_from_text(
        graph("sf.faust.impact", R"({"contact_ms": 8.0, "energy": 0.7})", "sf.resonator.modal", R"({"wet": 0.0})",
              100, 2000)));
    CHECK(native.stats.peak > 0.0f);
    CHECK(max_abs_diff(native, faust) < 1e-6);
}

TEST(faust_modal_matches_native_modal) {
    const char* imp = R"({"contact_ms": 2.0, "energy": 0.8, "noise_mix": 0.0})";
    auto native = render(project_from_text(graph("sf.excitation.impact", imp, "sf.resonator.modal", kNativeModal)));
    auto faust = render(project_from_text(graph("sf.excitation.impact", imp, "sf.faust.modal8", kFaustModal)));
    CHECK(faust.stats.peak > 0.01f);
    // float (Faust) vs double (native) state: small relative error only.
    CHECK(max_abs_diff(native, faust) < 1e-3 * native.stats.peak);
}

TEST(faust_graph_is_block_size_independent_and_time_invariant) {
    auto ref = render(project_from_text(graph("sf.faust.impact", "{}", "sf.faust.modal8", kFaustModal, 0)), 256);
    for (uint64_t f : {255u, 256u, 257u}) {
        for (uint32_t block : {64u, 256u, 100u}) {
            auto s = render(project_from_text(graph("sf.faust.impact", "{}", "sf.faust.modal8", kFaustModal, f)),
                            block);
            const auto& x = s.channels[0];
            bool silent = true;
            for (uint64_t i = 0; i < f; ++i) silent &= x[i] == 0.0f;
            CHECK(silent);
            double diff = 0.0;
            for (uint64_t i = f; i < x.size(); ++i) {
                diff = std::max(diff, std::fabs(double(x[i]) - ref.channels[0][i - f]));
            }
            if (diff > 1e-6) {
                sf_test::report(__FILE__, __LINE__, "trigger " + std::to_string(f) + " block " +
                                                        std::to_string(block) + " diff " + std::to_string(diff));
            }
        }
    }
}

TEST(faust_noise_and_filter_render) {
    auto p = project_from_text(R"({
      "format": "sonoforge.soundgraph", "schema_version": "0.1.0", "engine_min_version": "0.1.0",
      "project_id": "t", "name": "t",
      "audio": {"sample_rate": 48000, "output_channels": 1, "max_block_frames": 256},
      "seed": 1,
      "nodes": [
        {"id": "n", "type": "sf.faust.noise", "node_version": 1, "parameters": {"gain": 0.5}},
        {"id": "f", "type": "sf.faust.resonlp", "node_version": 1, "parameters": {"cutoff_hz": 500.0}},
        {"id": "out", "type": "sf.io.output", "node_version": 1, "parameters": {}}
      ],
      "connections": [
        {"from": {"node": "n", "port": "audio_out"}, "to": {"node": "f", "port": "audio_in"}},
        {"from": {"node": "f", "port": "audio_out"}, "to": {"node": "out", "port": "audio_in"}}
      ],
      "render": {"mode": "fixed", "duration_frames": 48000}
    })");
    auto filtered = render(p);
    CHECK_EQ(filtered.stats.non_finite, 0u);
    CHECK(filtered.stats.rms > 0.005);
    // Lowpassing white noise at 500 Hz removes most of its energy.
    p.nodes[1].parameters.set("cutoff_hz", Json(18000.0));
    auto open = render(p);
    CHECK(open.stats.rms > 2.0 * filtered.stats.rms);
    CHECK_EQ(max_abs_diff(render(p), open), 0.0);  // deterministic (fixed Faust seed)
}

TEST(faust_parameter_automation_reaches_zones) {
    auto p = project_from_text(graph("sf.faust.impact", "{}", "sf.faust.modal8", kFaustModal, 0, 48000));
    AutomationTrack t;
    t.target = {"res", "fundamental_hz"};
    t.interpolation = "step";
    t.points = {{0, 420.0}, {24000, 1500.0}};
    p.automation.push_back(t);
    EventDefinition second;
    second.frame = 24000;
    second.target = {"imp", "trigger"};
    second.event_id = 2;
    p.events.push_back(second);
    auto audio = render(p);
    auto crossings = [&](size_t a, size_t b) {
        size_t n = 0;
        const auto& x = audio.channels[0];
        for (size_t i = a + 1; i < b; ++i) n += (x[i - 1] < 0) != (x[i] < 0);
        return n;
    };
    // Second hit rings at a much higher pitch.
    CHECK(crossings(24000 + 480, 24000 + 4800) > 2 * crossings(480, 4800));
}

SF_TEST_MAIN()
