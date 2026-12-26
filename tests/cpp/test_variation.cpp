// Performance variation (macro `variation`, event `jitter_ms`), exact linear
// automation, sample-rate changes and the shared late reverb.

#include <cmath>
#include <set>

#include "../../dsp/native/node_base.hpp"
#include "sonoforge/random.hpp"
#include "test_helpers.hpp"

using namespace sonoforge;
using sf_test::max_abs_diff;
using sf_test::project_from_text;
using sf_test::render;

namespace {

// test.probe: port "smoothed" = parameter "value" through a 20 ms smoother,
// port "raw" = the parameter as delivered, port "click" = 1 on every trigger.
class ProbeNode final : public dsp::SegmentedNode {
public:
    ProbeNode() : SegmentedNode(2) {}

protected:
    bool on_prepare() override {
        value_.configure(sample_rate(), 20.0);
        return true;
    }
    void on_reset() noexcept override {
        value_.reset(param(0));
        click_ = false;
    }
    void on_parameter(uint32_t i, double v) noexcept override {
        if (i == 0) value_.set_target(v);
    }
    void on_trigger(uint32_t, uint64_t) noexcept override { click_ = true; }
    void render(const NodeIO& io, uint32_t offset, uint32_t count) noexcept override {
        for (uint32_t i = offset; i < offset + count; ++i) {
            output_channel(io, 0, 0)[i] = static_cast<float>(value_.next());
            output_channel(io, 1, 0)[i] = static_cast<float>(param(1));
            output_channel(io, 2, 0)[i] = click_ ? 1.0f : 0.0f;
            click_ = false;
        }
    }

private:
    dsp::LinearSmoother value_;
    bool click_ = false;
};

const NodeRegistry& test_registry() {
    static const NodeRegistry registry = [] {
        NodeRegistry r;
        register_builtin_nodes(r);
        NodeDescriptor d;
        d.type = "test.probe";
        d.label = "probe";
        d.category = "source";
        d.ports = {PortDescriptor{"trigger", PortKind::Event, 0, true, false, {}},
                   PortDescriptor{"smoothed", PortKind::Audio, 1, false, false, {}},
                   PortDescriptor{"raw", PortKind::Audio, 1, false, false, {}},
                   PortDescriptor{"click", PortKind::Audio, 1, false, false, {}}};
        for (const char* id : {"value", "raw_value"}) {
            ParameterDescriptor p;
            p.id = id;
            p.min_value = -10.0;
            p.max_value = 10.0;
            p.smoothing_ms = std::string(id) == "value" ? 20.0 : 0.0;
            d.parameters.push_back(p);
        }
        d.factory = [](const NodeCreateContext&) { return std::make_unique<ProbeNode>(); };
        r.add(d);
        return r;
    }();
    return registry;
}

// probe.<port> -> out, mono. `extra` starts with a comma when not empty.
Project probe_project(const std::string& port, const std::string& extra, uint64_t seed = 1, int frames = 9600,
                      int rate = 48000) {
    return project_from_text(R"({
      "format": "sonoforge.soundgraph", "schema_version": "0.1.0", "engine_min_version": "0.1.0",
      "project_id": "p", "name": "p",
      "audio": {"sample_rate": )" + std::to_string(rate) + R"(, "output_channels": 1, "max_block_frames": 256},
      "seed": )" + std::to_string(seed) + R"(,
      "nodes": [
        {"id": "n", "type": "test.probe", "node_version": 1, "parameters": {}},
        {"id": "out", "type": "sf.io.output", "node_version": 1, "parameters": {}}
      ],
      "connections": [{"from": {"node": "n", "port": ")" + port + R"("}, "to": {"node": "out", "port": "audio_in"}}],
      "render": {"mode": "fixed", "duration_frames": )" + std::to_string(frames) + "}" + extra + "}");
}

std::vector<float> run(const Project& p, uint32_t block = 256) {
    Diagnostics diags;
    RenderOptions options;
    options.block_frames = block;
    auto audio = render_project(p, test_registry(), options, diags);
    if (!audio) {
        for (const auto& d : diags.items()) sf_test::report(__FILE__, __LINE__, d.to_string());
        throw sf_test::RequireFailure{};
    }
    return audio->channels[0];
}

std::vector<size_t> clicks(const std::vector<float>& x) {
    std::vector<size_t> out;
    for (size_t i = 0; i < x.size(); ++i) {
        if (x[i] != 0.0f) out.push_back(i);
    }
    return out;
}

const char* kVariedMacro = R"(,
  "macros": {"force": {"type": "float", "value": 0.4, "minimum": 0.0, "maximum": 2.0, "variation": 0.1}},
  "bindings": [{"source": "macros.force", "target": {"node": "n", "parameter": "raw_value"},
                "transform": {"kind": "linear", "scale": 1.0, "offset": 0.0}}])";

double drawn_value(const Project& p) {
    auto r = validate_project(p, test_registry());
    REQUIRE(r.graph.has_value());
    return r.graph->nodes[0].parameters[1];
}

}  // namespace

// ---- macro variation ---------------------------------------------------------

TEST(gaussian_draws_are_standard_normal) {
    Random r(3);
    double sum = 0, sq = 0, cube = 0, within = 0;
    const int n = 200000;
    for (int i = 0; i < n; ++i) {
        const double g = r.next_gaussian();
        sum += g;
        sq += g * g;
        cube += g * g * g;
        within += std::fabs(g) < 1.0 ? 1 : 0;
    }
    CHECK_NEAR(sum / n, 0.0, 0.01);
    CHECK_NEAR(sq / n, 1.0, 0.015);
    CHECK_NEAR(cube / n, 0.0, 0.03);
    CHECK_NEAR(within / n, 0.6827, 0.005);
}

TEST(macro_variation_has_the_declared_spread) {
    // sigma = variation * (maximum - minimum) = 0.1 * 2 = 0.2 around 1.0 (5 sigma from the limits).
    auto p = probe_project("raw", kVariedMacro);
    p.find_macro("force")->value = Json(1.0);
    const int n = 4000;
    double sum = 0, sq = 0;
    std::set<double> distinct;
    for (int s = 0; s < n; ++s) {
        p.seed = static_cast<uint64_t>(s);
        const double v = drawn_value(p);
        sum += v;
        sq += (v - 1.0) * (v - 1.0);
        distinct.insert(v);
    }
    CHECK_NEAR(sum / n, 1.0, 0.012);
    CHECK_NEAR(std::sqrt(sq / n), 0.2, 0.008);
    CHECK_EQ(distinct.size(), static_cast<size_t>(n));  // every seed is another take
}

TEST(macro_variation_is_clamped_to_the_macro_range) {
    auto p = probe_project("raw", kVariedMacro);
    p.find_macro("force")->variation = 0.5;  // sigma 1.0 around 0.4 in [0, 2]
    int low = 0, high = 0;
    const int n = 4000;
    for (int s = 0; s < n; ++s) {
        p.seed = static_cast<uint64_t>(s);
        const double v = drawn_value(p);
        REQUIRE(v >= 0.0 && v <= 2.0);
        low += v == 0.0 ? 1 : 0;
        high += v == 2.0 ? 1 : 0;
    }
    CHECK_NEAR(double(low) / n, 0.3446, 0.03);   // P(N < -0.4)
    CHECK_NEAR(double(high) / n, 0.0548, 0.015);  // P(N > 1.6)
}

TEST(macro_variation_is_deterministic_and_per_macro) {
    auto p = probe_project("raw", kVariedMacro);
    CHECK_EQ(drawn_value(p), drawn_value(p));
    const auto a = run(p, 256), b = run(p, 37);
    CHECK(a == b);
    CHECK_NEAR(a[0], drawn_value(p), 1e-6);  // the render uses the drawn value

    // The stream depends on the macro id only: another macro does not disturb it.
    auto q = p;
    MacroDefinition other = q.macros[0];
    other.id = "another";
    q.macros.insert(q.macros.begin(), other);
    CHECK_EQ(drawn_value(p), drawn_value(q));
    q.bindings[0].source = "macros.another";
    CHECK(drawn_value(p) != drawn_value(q));

    // Without the field, or with 0, the written value is used as it is.
    p.find_macro("force")->variation = 0.0;
    CHECK_EQ(drawn_value(p), 0.4);
}

// ---- event jitter --------------------------------------------------------------

TEST(event_jitter_stays_within_bounds_and_covers_them) {
    auto p = probe_project("click", R"(, "events": [
        {"frame": 4800, "target": {"node": "n", "port": "trigger"}, "type": "trigger", "jitter_ms": 1.0}])");
    int lo = 1000000, hi = 0;
    double sum = 0, sq = 0;
    const int n = 3000;
    for (int s = 0; s < n; ++s) {
        p.seed = static_cast<uint64_t>(s);
        auto r = validate_project(p, test_registry());
        REQUIRE(r.graph.has_value());
        const int f = static_cast<int>(r.graph->events[0].frame);
        lo = std::min(lo, f);
        hi = std::max(hi, f);
        sum += f - 4800;
        sq += double(f - 4800) * (f - 4800);
    }
    CHECK_EQ(lo, 4752);  // +-1 ms = +-48 frames, both ends reached
    CHECK_EQ(hi, 4848);
    CHECK_NEAR(sum / n, 0.0, 1.6);
    CHECK_NEAR(std::sqrt(sq / n), 97.0 / std::sqrt(12.0), 0.8);  // uniform
}

TEST(event_jitter_never_precedes_frame_zero_and_keeps_order) {
    // 20 hits 1 ms apart, each moving by up to 10 ms: definition order is lost.
    std::string events;
    for (int i = 0; i < 20; ++i) {
        events += (i ? "," : "") + std::string(R"({"frame": )") + std::to_string(48 * i) +
                  R"(, "target": {"node": "n", "port": "trigger"}, "type": "trigger", "jitter_ms": 10})";
    }
    auto p = probe_project("click", ", \"events\": [" + events + "]");
    bool reordered = false, at_zero = false;
    for (uint64_t s = 0; s < 40; ++s) {
        p.seed = s;
        auto r = validate_project(p, test_registry());
        REQUIRE(r.graph.has_value());
        const auto& ev = r.graph->events;
        std::set<size_t> frames;
        for (size_t i = 0; i < ev.size(); ++i) {
            frames.insert(static_cast<size_t>(ev[i].frame));
            CHECK(ev[i].frame <= 48 * 19 + 480);
            at_zero |= ev[i].frame == 0;
            if (i == 0) continue;
            CHECK(ev[i].frame >= ev[i - 1].frame);
            reordered |= ev[i].order < ev[i - 1].order;
        }
        const auto x = run(p, 256);
        CHECK(clicks(x) == std::vector<size_t>(frames.begin(), frames.end()));  // fired exactly there
        if (s < 5) CHECK(x == run(p, 7));
    }
    CHECK(reordered);
    CHECK(at_zero);
}

TEST(event_jitter_does_not_move_automation) {
    const std::string automation = R"(, "automation": [{"target": {"node": "n", "parameter": "value"},
        "interpolation": "linear", "points": [{"frame": 1000, "value": 0}, {"frame": 3000, "value": 1}]}])";
    const std::string event = R"(, "events": [{"frame": 2000, "target": {"node": "n", "port": "trigger"},
        "type": "trigger", "jitter_ms": 15}])";
    CHECK(run(probe_project("smoothed", automation)) == run(probe_project("smoothed", automation + event)));
}

// ---- documents without the new fields ----------------------------------------------

TEST(documents_without_variation_are_unchanged) {
    // Same event frames, ids and parameters as written; nothing random is added.
    for (const auto& f : sf_test::all_project_files()) {
        auto p = sf_test::load_preset(f);
        bool uses_new_fields = false;
        for (const auto& m : p.macros) uses_new_fields |= m.variation != 0.0;
        for (const auto& e : p.events) uses_new_fields |= e.jitter_ms != 0.0;
        if (uses_new_fields) continue;
        auto r = sf_test::validate(p);
        REQUIRE(r.graph.has_value());
        CHECK(r.graph->variations.empty());
        CHECK_EQ(r.graph->events.size(), p.events.size());
        for (const auto& e : r.graph->events) CHECK_EQ(static_cast<int64_t>(e.frame), p.events[e.order].frame);
        const std::string text = project_to_json(p).dump(2);
        CHECK(text.find("\"variation\"") == std::string::npos);
        CHECK(text.find("\"jitter_ms\"") == std::string::npos);
    }
    // Explicit zeros mean the same as leaving the fields out.
    const std::string plain = R"(, "macros": {"m": {"type": "float", "value": 0.3, "minimum": 0, "maximum": 1@V}},
      "bindings": [{"source": "macros.m", "target": {"node": "n", "parameter": "raw_value"}, "transform": {"kind": "linear"}}],
      "events": [{"frame": 100, "target": {"node": "n", "port": "trigger"}, "type": "trigger"@J}])";
    auto fill = [&](const std::string& v, const std::string& j) {
        std::string s = plain;
        s.replace(s.find("@V"), 2, v);
        s.replace(s.find("@J"), 2, j);
        return s;
    };
    for (const char* port : {"raw", "click"}) {
        CHECK(run(probe_project(port, fill("", ""))) ==
              run(probe_project(port, fill(R"(, "variation": 0)", R"(, "jitter_ms": 0)"))));
    }
}

// ---- takes of one compiled plan --------------------------------------------------------

TEST(plan_takes_redraw_macros_jitter_and_event_ids) {
    auto p = probe_project("raw", std::string(kVariedMacro) + R"(, "events": [
        {"frame": 4800, "target": {"node": "n", "port": "trigger"}, "type": "trigger", "jitter_ms": 5}])");
    auto click = p;
    click.connections[0].from.port = "click";
    auto take = [&](const Project& project, uint64_t t, uint32_t block) {
        auto r = validate_project(project, test_registry());
        Diagnostics diags;
        auto plan = ExecutionPlan::build(*r.graph, 256, diags);
        REQUIRE(plan != nullptr);
        plan->reset(t);
        std::vector<float> x(9600);
        for (uint32_t done = 0; done < x.size(); done += block) {
            float* out = x.data() + done;
            plan->process_block(std::min<uint32_t>(block, static_cast<uint32_t>(x.size()) - done), &out);
        }
        return x;
    };
    CHECK(take(p, 0, 256) == run(p));  // take 0 is the compiled performance
    CHECK(take(p, 5, 256) == take(p, 5, 100));
    std::set<float> values;
    std::set<size_t> frames;
    for (uint64_t t = 0; t < 20; ++t) {
        values.insert(take(p, t, 256)[9000]);
        const auto c = clicks(take(click, t, 256));
        REQUIRE(c.size() == 1);
        CHECK(c[0] >= 4560 && c[0] <= 5040);
        frames.insert(c[0]);
    }
    CHECK_EQ(values.size(), 20u);
    CHECK(frames.size() >= 17);
}

// ---- automation -------------------------------------------------------------------------

TEST(linear_automation_has_no_lag) {
    const std::string automation = R"(, "automation": [{"target": {"node": "n", "parameter": "value"},
        "interpolation": "linear", "points": [{"frame": 501, "value": 0}, {"frame": 2507, "value": 8},
        {"frame": 2600, "value": -3}, {"frame": 7000, "value": 5}]}])";
    auto p = probe_project("smoothed", automation);
    auto r = validate_project(p, test_registry());
    REQUIRE(r.graph.has_value());
    const auto x = run(p);
    double worst = 0.0;
    for (size_t i = 0; i < x.size(); ++i) {
        worst = std::max(worst, std::fabs(x[i] - r.graph->automation[0].value_at(static_cast<int64_t>(i))));
    }
    CHECK(worst < 1e-5);  // was a lag of the smoothing time: 960 frames * 8/2006 per frame = 3.8
    for (uint32_t block : {1u, 7u, 64u, 1000u}) CHECK(x == run(p, block));
}

TEST(linear_automation_has_no_lag_in_a_real_node) {
    auto p = project_from_text(R"({
      "format": "sonoforge.soundgraph", "schema_version": "0.1.0", "engine_min_version": "0.1.0",
      "project_id": "t", "name": "t",
      "audio": {"sample_rate": 48000, "output_channels": 1, "max_block_frames": 256}, "seed": 1,
      "nodes": [
        {"id": "osc", "type": "sf.source.sine", "node_version": 1, "parameters": {"frequency_hz": 1000.0}},
        {"id": "out", "type": "sf.io.output", "node_version": 1, "parameters": {}}
      ],
      "connections": [{"from": {"node": "osc", "port": "audio_out"}, "to": {"node": "out", "port": "audio_in"}}],
      "automation": [{"target": {"node": "osc", "parameter": "gain"}, "interpolation": "linear",
                      "points": [{"frame": 0, "value": 0.0}, {"frame": 4800, "value": 1.0}]}],
      "render": {"mode": "fixed", "duration_frames": 6000}
    })");
    const auto x = render(p).channels[0];
    double worst = 0.0;
    for (size_t i = 0; i < x.size(); ++i) {
        const double g = std::min(1.0, double(i) / 4800.0);
        worst = std::max(worst, std::fabs(x[i] - g * std::sin(2.0 * dsp::kPi * 1000.0 * double(i) / 48000.0)));
    }
    CHECK(worst < 1e-5);
}

TEST(manual_changes_stay_smooth_and_rejoin_the_curve) {
    auto p = probe_project("smoothed", R"(, "automation": [{"target": {"node": "n", "parameter": "value"},
        "interpolation": "linear", "points": [{"frame": 0, "value": 0}, {"frame": 9600, "value": 1}]}])");
    auto r = validate_project(p, test_registry());
    Diagnostics diags;
    auto plan = ExecutionPlan::build(*r.graph, 256, diags);
    REQUIRE(plan != nullptr);
    std::vector<float> x(9600);
    for (uint32_t done = 0; done < 9600; done += 256) {
        if (done == 2560) plan->add_live_parameter(0, 0, 5.0f);
        float* out = x.data() + done;
        plan->process_block(std::min(256u, 9600u - done), &out);
    }
    double biggest_step = 0.0;
    for (size_t i = 1; i < x.size(); ++i) biggest_step = std::max(biggest_step, std::fabs(double(x[i]) - x[i - 1]));
    CHECK(biggest_step < 1.01 * 5.0 / 960.0);  // never faster than the 20 ms smoothing
    CHECK_NEAR(x[2560 + 1100], (2560.0 + 1100.0) / 9600.0, 1e-5);  // back on the curve after that time

    // A change before the curve starts is held until then, and also rejoins
    // without a jump.
    auto late = probe_project("smoothed", R"(, "automation": [{"target": {"node": "n", "parameter": "value"},
        "interpolation": "linear", "points": [{"frame": 4800, "value": 0}, {"frame": 9600, "value": 1}]}])");
    auto rl = validate_project(late, test_registry());
    plan = ExecutionPlan::build(*rl.graph, 256, diags);
    plan->add_live_parameter(0, 0, 5.0f);
    for (uint32_t done = 0; done < 9600; done += 256) {
        float* out = x.data() + done;
        plan->process_block(std::min(256u, 9600u - done), &out);
    }
    CHECK_NEAR(x[4800], 5.0, 1e-6);
    biggest_step = 0.0;
    for (size_t i = 1; i < x.size(); ++i) biggest_step = std::max(biggest_step, std::fabs(double(x[i]) - x[i - 1]));
    CHECK(biggest_step < 1.01 * 5.0 / 960.0);
    CHECK_NEAR(x[7200], 0.5, 1e-5);

    // No automation: plain 20 ms smoothing.
    auto q = probe_project("smoothed", "");
    auto rq = validate_project(q, test_registry());
    plan = ExecutionPlan::build(*rq.graph, 2048, diags);
    plan->add_live_parameter(0, 0, 1.0f);
    std::vector<float> y(2048);
    float* out = y.data();
    plan->process_block(2048, &out);
    CHECK_NEAR(y[479], 0.5, 1e-6);
    CHECK_NEAR(y[959], 1.0, 1e-6);
}

// ---- sample rate ---------------------------------------------------------------------------

TEST(sample_rate_change_keeps_the_timing) {
    const std::string body = R"(, "events": [
        {"frame": 0, "target": {"node": "n", "port": "trigger"}, "type": "trigger"},
        {"frame": 12000, "target": {"node": "n", "port": "trigger"}, "type": "trigger"},
        {"frame": 24000, "target": {"node": "n", "port": "trigger"}, "type": "trigger"}],
      "automation": [{"target": {"node": "n", "parameter": "value"}, "interpolation": "linear",
        "points": [{"frame": 4800, "value": 0}, {"frame": 4801, "value": 1}, {"frame": 4802, "value": 2}, {"frame": 28800, "value": 4}]}])";
    for (double rate : {44100.0, 96000.0, 22050.0, 8000.0}) {
        auto p = probe_project("click", body, 1, 48000);
        set_project_sample_rate(p, rate);
        CHECK_EQ(p.audio.sample_rate, rate);
        CHECK_EQ(p.render->duration_frames, static_cast<int64_t>(rate));
        const auto hits = clicks(run(p));
        REQUIRE(hits.size() == 3);
        for (size_t i = 0; i < 3; ++i) CHECK_NEAR(double(hits[i]) / rate, 0.25 * double(i), 0.51 / rate);
        const auto& pts = p.automation[0].points;  // still strictly increasing
        for (size_t i = 1; i < pts.size(); ++i) CHECK(pts[i].frame > pts[i - 1].frame);
        CHECK_NEAR(double(pts.back().frame) / rate, 0.6, 0.51 / rate);
    }
    auto same = probe_project("click", body);
    const auto before = project_to_json(same);
    set_project_sample_rate(same, 48000.0);
    CHECK(before == project_to_json(same));
    // Tail settings are lengths too.
    auto tail = sf_test::load_preset("presets/metal_sword_impact.sfgraph.json");
    tail.render = RenderSettings{};
    tail.render->max_frames = 96000;
    set_project_sample_rate(tail, tail.audio.sample_rate / 2.0);
    CHECK_EQ(tail.render->tail_hold_frames, 2400);
    CHECK_EQ(tail.render->max_frames, 48000);
}

// ---- late reverb ------------------------------------------------------------------------------

namespace {

// Impulse response of a reverb node (mono port, or one channel of stereo_out).
RenderedAudio impulse_response(const std::string& type, const std::string& params, double seconds, int rate = 48000,
                               bool stereo = false, uint32_t block = 256) {
    auto p = project_from_text(R"({
      "format": "sonoforge.soundgraph", "schema_version": "0.1.0", "engine_min_version": "0.1.0",
      "project_id": "p", "name": "p",
      "audio": {"sample_rate": )" + std::to_string(rate) + R"(, "output_channels": )" + (stereo ? "2" : "1") +
        R"(, "max_block_frames": 256}, "seed": 1,
      "nodes": [
        {"id": "n", "type": "test.probe", "node_version": 1, "parameters": {}},
        {"id": "rev", "type": ")" + type + R"(", "node_version": 1, "parameters": )" + params + R"(},
        {"id": "out", "type": "sf.io.output", "node_version": 1, "parameters": {}}
      ],
      "connections": [
        {"from": {"node": "n", "port": "click"}, "to": {"node": "rev", "port": "audio_in"}},
        {"from": {"node": "rev", "port": ")" + (stereo ? "stereo_out" : "audio_out") + R"("}, "to": {"node": "out", "port": "audio_in"}}],
      "events": [{"frame": 0, "target": {"node": "n", "port": "trigger"}, "type": "trigger"}],
      "render": {"mode": "fixed", "duration_frames": )" + std::to_string(static_cast<int>(seconds * rate)) + "}}");
    Diagnostics diags;
    RenderOptions options;
    options.block_frames = block;
    auto audio = render_project(p, test_registry(), options, diags);
    REQUIRE(audio.has_value());
    CHECK_EQ(audio->stats.non_finite, 0u);
    return *audio;
}

// T60 in the octave around `hz`: slope of the Schroeder integral, -5 .. -35 dB.
double measured_t60(const std::vector<float>& x, double hz, double sr) {
    std::vector<double> y(x.begin(), x.end());
    for (int pass = 0; pass < 3; ++pass) {  // cascaded constant-peak band-passes, Q = 1.4
        const double w = 2.0 * dsp::kPi * hz / sr, alpha = std::sin(w) / 2.8, a0 = 1.0 + alpha;
        const double b0 = alpha / a0, a1 = -2.0 * std::cos(w) / a0, a2 = (1.0 - alpha) / a0;
        double x1 = 0, x2 = 0, y1 = 0, y2 = 0;
        for (double& v : y) {
            const double o = b0 * (v - x2) - a1 * y1 - a2 * y2;
            x2 = x1;
            x1 = v;
            y2 = y1;
            y1 = o;
            v = o;
        }
    }
    std::vector<double> level(y.size());
    double e = 0.0;
    for (size_t i = y.size(); i-- > 0;) {
        e += y[i] * y[i];
        level[i] = e;
    }
    double sx = 0, sy = 0, sxx = 0, sxy = 0, n = 0;
    for (size_t i = 0; i < level.size(); ++i) {
        const double db = 10.0 * std::log10(level[i] / e + 1e-30), t = double(i) / sr;
        if (db > -5.0) continue;
        if (db < -35.0) break;
        sx += t;
        sy += db;
        sxx += t * t;
        sxy += t * db;
        ++n;
    }
    return -60.0 * (n * sxx - sx * sx) / (n * sxy - sx * sy);
}

// Share of samples above 10 % of the peak, from `from` to `from` + 60 ms
// (Gaussian noise: ~0.7, separate echoes: ~0).
double echo_density(const std::vector<float>& x, double from, double sr) {
    const auto a = static_cast<size_t>(from * sr), b = static_cast<size_t>((from + 0.06) * sr);
    float peak = 0.0f;
    for (size_t i = a; i < b; ++i) peak = std::max(peak, std::fabs(x[i]));
    size_t n = 0;
    for (size_t i = a; i < b; ++i) n += std::fabs(x[i]) > 0.1f * peak ? 1 : 0;
    std::fprintf(stderr, "    echo density %.3f\n", double(n) / double(b - a));
    return double(n) / double(b - a);
}

std::string space(double room, double low, double mid, double high) {
    char s[400];
    std::snprintf(s, sizeof(s),
                  R"({"distance_m": 1, "room_size_m": %g, "t60_low": %g, "t60_mid": %g, "t60_high": %g,
                      "reverb_db": 0, "floor_reflect": 0, "wall_reflect": 0})",
                  room, low, mid, high);
    return s;
}

}  // namespace

TEST(late_reverb_is_dense) {
    // A one-sample click is the hardest case. The earlier 8- and 4-line networks
    // reached 0.046 (space) and 0.05 / 0.01 (room) even with a 0.1 ms pulse.
    CHECK(echo_density(impulse_response("sf.effect.space", space(4, 1, 1, 1), 0.3).channels[0], 0.06, 48000) > 0.6);
    CHECK(echo_density(impulse_response("sf.effect.space", space(12, 3, 2.5, 1), 0.5).channels[0], 0.2, 48000) > 0.6);
    CHECK(echo_density(impulse_response("sf.effect.room", R"({"size": 0.4, "decay_s": 0.6, "mix": 1, "early": 0})", 0.3)
                           .channels[0], 0.06, 48000) > 0.55);
    CHECK(echo_density(impulse_response("sf.effect.room", R"({"size": 1, "decay_s": 2, "mix": 1, "early": 0})", 0.3)
                           .channels[0], 0.06, 48000) > 0.55);
}

TEST(space_t60_is_accurate_in_three_bands) {
    struct Case {
        double room, low, mid, high;
        int rate;
    };
    for (const Case& c : {Case{4, 1, 1, 1, 48000}, Case{4, 1.5, 1, 0.4, 48000}, Case{4, 1.5, 1, 0.4, 96000},
                          Case{4, 1.5, 1, 0.4, 44100}, Case{12, 3, 2.5, 1, 48000}, Case{2, 0.4, 0.5, 0.3, 48000},
                          Case{8, 1, 2, 1.5, 48000}}) {
        // From 100 ms, once every line has been filled.
        auto x = impulse_response("sf.effect.space", space(c.room, c.low, c.mid, c.high), 1.6 * std::max(c.low, c.mid),
                                  c.rate).channels[0];
        x.erase(x.begin(), x.begin() + 100);  // the direct click is not part of the decay
        const double low = measured_t60(x, 110, c.rate), mid = measured_t60(x, 1000, c.rate),
                     high = measured_t60(x, 10000, c.rate);
        std::fprintf(stderr, "    room %g m @%d: asked %.2f %.2f %.2f  measured %.3f %.3f %.3f\n", c.room, c.rate, c.low,
                     c.mid, c.high, low, mid, high);
        CHECK_NEAR(low / c.low, 1.0, c.room < 4 ? 0.25 : 0.15);  // few modes per octave down there
        CHECK_NEAR(mid / c.mid, 1.0, 0.07);
        CHECK_NEAR(high / c.high, 1.0, 0.07);
    }
}

TEST(room_t60_follows_decay_and_damping) {
    for (double damping : {0.0, 0.5, 1.0}) {
        for (double size : {0.2, 0.8}) {
            char params[200];
            std::snprintf(params, sizeof(params),
                          R"({"size": %g, "decay_s": 1.0, "damping": %g, "mix": 1, "early": 0})", size, damping);
            const auto x = impulse_response("sf.effect.room", params, 1.6).channels[0];
            // The documented law: 1/T(10k) = 1/T + a / (60 tau).
            const double fc = 12000.0 * std::pow(0.125, damping), tau = 0.0379 * (0.35 + 1.25 * size);
            const double a = 6.5 * std::log10(1.0 + 1e8 / (fc * fc));
            const double expected = 1.0 / (1.0 + a / (60.0 * tau));
            CHECK_NEAR(measured_t60(x, 110, 48000), 1.0, 0.15);
            CHECK_NEAR(measured_t60(x, 10000, 48000) / expected, 1.0, 0.12);
        }
    }
}

TEST(late_reverb_is_block_independent_and_stable_at_extremes) {
    const std::string normal = space(4, 1.5, 1, 0.4);
    const auto ref = impulse_response("sf.effect.space", normal, 1.0);
    for (uint32_t block : {1u, 37u, 200u}) {
        CHECK_EQ(max_abs_diff(ref, impulse_response("sf.effect.space", normal, 1.0, 48000, false, block)), 0.0);
    }
    // Very different decays per band: the shelves must never push the loop above unity.
    for (const std::string& p : {space(30, 10, 0.05, 10), space(1, 10, 0.05, 10), space(30, 0.05, 10, 0.05),
                                 space(30, 10, 10, 0.05), space(30, 0.05, 0.05, 10), space(1, 0.05, 0.05, 0.05)}) {
        for (int rate : {8000, 48000, 192000}) {
            const auto x = impulse_response("sf.effect.space", p, 4.0, rate).channels[0];
            const size_t q = x.size() / 4;
            CHECK(sf_test::rms(x, 3 * q, 4 * q) <= sf_test::rms(x, q, 2 * q) + 1e-12);
            for (size_t i = 10; i < x.size(); ++i) REQUIRE(std::fabs(x[i]) < 1.0f);
        }
    }
}

TEST(late_reverb_modulation_does_not_detune) {
    // A steady 2 kHz tone through a long, fully wet room stays within a few
    // cents: share of the energy inside +-4 cents.
    auto p = project_from_text(R"({
      "format": "sonoforge.soundgraph", "schema_version": "0.1.0", "engine_min_version": "0.1.0",
      "project_id": "p", "name": "p",
      "audio": {"sample_rate": 48000, "output_channels": 1, "max_block_frames": 256}, "seed": 1,
      "nodes": [
        {"id": "osc", "type": "sf.source.sine", "node_version": 1, "parameters": {"frequency_hz": 2000.0}},
        {"id": "rev", "type": "sf.effect.room", "node_version": 1,
         "parameters": {"size": 0.5, "decay_s": 3, "damping": 0, "mix": 1, "early": 0}},
        {"id": "out", "type": "sf.io.output", "node_version": 1, "parameters": {}}
      ],
      "connections": [{"from": {"node": "osc", "port": "audio_out"}, "to": {"node": "rev", "port": "audio_in"}},
                      {"from": {"node": "rev", "port": "audio_out"}, "to": {"node": "out", "port": "audio_in"}}],
      "render": {"mode": "fixed", "duration_frames": 480000}
    })");
    const auto x = render(p).channels[0];
    const size_t a = 192000, n = 288000;  // 6 s, bins 1/6 Hz apart
    double total = 0.0, inside = 0.0;
    for (size_t i = 0; i < n; ++i) total += double(x[a + i]) * x[a + i];
    const int half = static_cast<int>(2000.0 * (std::exp2(4.0 / 1200.0) - 1.0) * 6.0);
    for (int k = -half; k <= half; ++k) {
        const double w = 2.0 * dsp::kPi * (2000.0 + k / 6.0) / 48000.0;
        double re = 0, im = 0;
        for (size_t i = 0; i < n; ++i) {
            re += x[a + i] * std::cos(w * double(i));
            im += x[a + i] * std::sin(w * double(i));
        }
        inside += 2.0 * (re * re + im * im) / double(n);
    }
    std::fprintf(stderr, "    energy within +-4 cents: %.5f\n", inside / total);
    CHECK(inside / total > 0.995);
}

TEST(stereo_output_is_decorrelated_and_matches_mono) {
    const std::string cases[][2] = {{"sf.effect.space", space(4, 1, 1, 0.6)},
                                    {"sf.effect.room", R"({"size": 0.4, "decay_s": 0.8, "mix": 1, "early": 0})"}};
    for (const auto& c : cases) {
        const auto mono = impulse_response(c[0], c[1], 1.0).channels[0];
        const auto stereo = impulse_response(c[0], c[1], 1.0, 48000, true);
        const auto &l = stereo.channels[0], &r = stereo.channels[1];
        double ll = 0, rr = 0, lr = 0, worst = 0;
        for (size_t i = 100; i < l.size(); ++i) {
            ll += double(l[i]) * l[i];
            rr += double(r[i]) * r[i];
            lr += double(l[i]) * r[i];
            worst = std::max(worst, std::fabs(double(l[i]) - mono[i]));
        }
        CHECK(std::fabs(lr) / std::sqrt(ll * rr) < 0.1);
        CHECK_NEAR(10.0 * std::log10(ll / rr), 0.0, 0.7);
        CHECK(worst < 1e-6);  // without early reflections the left channel is the mono output
    }
}

SF_TEST_MAIN()
