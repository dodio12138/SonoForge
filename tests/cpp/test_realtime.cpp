// Real-time engine tests: SPSC queue, live triggers/parameters, plan hot-swap,
// deferred deletion and a two-thread stress test (run under sanitizers).

#include <atomic>
#include <cstdlib>
#include <limits>
#include <new>
#include <thread>

#include "test_helpers.hpp"

// Counts heap use of the current thread, to prove that the audio side has none.
namespace {
thread_local bool g_count_heap = false;
thread_local size_t g_heap_calls = 0;
void* counted_alloc(std::size_t n) {
    if (g_count_heap) ++g_heap_calls;
    if (void* p = std::malloc(n ? n : 1)) return p;
    throw std::bad_alloc();
}
void counted_free(void* p) noexcept {
    if (g_count_heap && p != nullptr) ++g_heap_calls;
    std::free(p);
}
}  // namespace
void* operator new(std::size_t n) { return counted_alloc(n); }
void* operator new[](std::size_t n) { return counted_alloc(n); }
// std::stable_sort takes its buffer from the nothrow form; replace the whole family.
void* operator new(std::size_t n, const std::nothrow_t&) noexcept {
    if (g_count_heap) ++g_heap_calls;
    return std::malloc(n ? n : 1);
}
void* operator new[](std::size_t n, const std::nothrow_t& t) noexcept { return operator new(n, t); }
void operator delete(void* p) noexcept { counted_free(p); }
void operator delete[](void* p) noexcept { counted_free(p); }
void operator delete(void* p, std::size_t) noexcept { counted_free(p); }
void operator delete[](void* p, std::size_t) noexcept { counted_free(p); }

using namespace sonoforge;
using sf_test::project_from_text;

namespace {

std::string mono_impact_project(const std::string& modal = "{}", const std::string& events = "[]") {
    return R"({
      "format": "sonoforge.soundgraph", "schema_version": "0.1.0", "engine_min_version": "0.1.0",
      "project_id": "rt", "name": "rt",
      "audio": {"sample_rate": 48000, "output_channels": 1, "max_block_frames": 256},
      "seed": 9,
      "nodes": [
        {"id": "imp", "type": "sf.excitation.impact", "node_version": 1, "parameters": {"noise_mix": 0.5}},
        {"id": "res", "type": "sf.resonator.modal", "node_version": 1, "parameters": )" + modal + R"(},
        {"id": "out", "type": "sf.io.output", "node_version": 1, "parameters": {}}
      ],
      "connections": [
        {"from": {"node": "imp", "port": "audio_out"}, "to": {"node": "res", "port": "excitation_in"}},
        {"from": {"node": "res", "port": "audio_out"}, "to": {"node": "out", "port": "audio_in"}}
      ],
      "events": )" + events + R"(,
      "render": {"mode": "fixed", "duration_frames": 9600}
    })";
}

std::string sine_project(double freq, int channels = 1) {
    return R"({
      "format": "sonoforge.soundgraph", "schema_version": "0.1.0", "engine_min_version": "0.1.0",
      "project_id": "s", "name": "s",
      "audio": {"sample_rate": 48000, "output_channels": )" + std::to_string(channels) + R"(, "max_block_frames": 256},
      "seed": 1,
      "nodes": [
        {"id": "osc", "type": "sf.source.sine", "node_version": 1, "parameters": {"frequency_hz": )" +
           std::to_string(freq) + R"(, "gain": 0.5}},
        )" + (channels == 2 ? R"({"id": "st", "type": "sf.utility.mono_to_stereo", "node_version": 1, "parameters": {}},)" : "") + R"(
        {"id": "out", "type": "sf.io.output", "node_version": 1, "parameters": {}}
      ],
      "connections": [)" + (channels == 2
            ? R"({"from": {"node": "osc", "port": "audio_out"}, "to": {"node": "st", "port": "audio_in"}},
                 {"from": {"node": "st", "port": "audio_out"}, "to": {"node": "out", "port": "audio_in"}})"
            : R"({"from": {"node": "osc", "port": "audio_out"}, "to": {"node": "out", "port": "audio_in"}})") + R"(]
    })";
}

// Pulls `frames` mono frames from the engine in blocks of `block`.
// process() must never touch the heap, whatever the test does.
std::vector<float> pull(RealtimeEngine& rt, uint32_t frames, uint32_t block) {
    std::vector<float> out(frames, 0.0f);
    g_heap_calls = 0;
    g_count_heap = true;
    for (uint32_t done = 0; done < frames; done += block) {
        float* ptr = out.data() + done;
        rt.process(&ptr, 1, std::min(block, frames - done));
    }
    g_count_heap = false;
    if (g_heap_calls != 0) {
        sf_test::report(__FILE__, __LINE__, "process() used the heap " + std::to_string(g_heap_calls) + " times");
    }
    return out;
}

// Impact (no noise, so one hit is like the other) with a varied energy macro.
std::string varied_project(const std::string& events = "[]") {
    std::string text = mono_impact_project(R"({"decay_s": 0.05})", events);
    text.replace(text.find("\"noise_mix\": 0.5"), 16, "\"noise_mix\": 0.0");
    text.replace(text.find("\"events\""), 8, R"("macros": {
        "force": {"type": "float", "value": 0.5, "minimum": 0.0, "maximum": 1.0, "variation": 0.15},
        "tone": {"type": "float", "value": 0.5, "minimum": 0.0, "maximum": 1.0, "variation": 0.1}},
      "bindings": [
        {"source": "macros.force", "target": {"node": "imp", "parameter": "energy"}, "transform": {"kind": "linear"}},
        {"source": "macros.tone", "target": {"node": "res", "parameter": "fundamental_hz"},
         "transform": {"kind": "exponential", "minimum": 200, "maximum": 800}}],
      "events")");
    return text;
}

double peak(const std::vector<float>& x) {
    double p = 0.0;
    for (float v : x) p = std::max(p, std::fabs(double(v)));
    return p;
}

double difference(const std::vector<float>& a, const std::vector<float>& b) {
    double d = 0.0;
    for (size_t i = 0; i < a.size(); ++i) d = std::max(d, std::fabs(double(a[i]) - b[i]));
    return d;
}

// test.faulty: outputs its "level" parameter; "fault" (event) corrupts its
// state so that it outputs NaN (or Inf) until it is reset.
class FaultyNode final : public IDspNode {
public:
    void set_initial_parameter(uint32_t, double v) override { initial_ = v; }
    bool prepare(double, uint32_t) override {
        reset();
        return true;
    }
    void reset() noexcept override {
        level_ = initial_;
        state_ = 0.0;
    }
    void process(const ProcessContext& ctx, const NodeIO& io) noexcept override {
        for (const auto& e : ctx.parameter_events) level_ = e.value;
        for (const auto& e : ctx.trigger_events) {
            state_ = e.event_id == 1 ? std::numeric_limits<double>::infinity() : std::numeric_limits<double>::quiet_NaN();
        }
        for (uint32_t i = 0; i < ctx.frame_count; ++i) {
            io.audio_outputs[0].channels[0][i] = static_cast<float>(level_ + state_);
        }
    }

private:
    double initial_ = 0.0, level_ = 0.0, state_ = 0.0;
};

const NodeRegistry& faulty_registry() {
    static const NodeRegistry registry = [] {
        NodeRegistry r;
        register_builtin_nodes(r);
        NodeDescriptor d;
        d.type = "test.faulty";
        d.category = "source";
        d.ports = {PortDescriptor{"fault", PortKind::Event, 0, true, false, {}},
                   PortDescriptor{"audio_out", PortKind::Audio, 1, false, false, {}}};
        ParameterDescriptor p;
        p.id = "level";
        d.parameters.push_back(p);
        d.factory = [](const NodeCreateContext&) { return std::make_unique<FaultyNode>(); };
        r.add(d);
        return r;
    }();
    return registry;
}

size_t zero_crossings(const std::vector<float>& x, size_t a, size_t b) {
    size_t n = 0;
    for (size_t i = a + 1; i < b && i < x.size(); ++i) n += (x[i - 1] < 0) != (x[i] < 0);
    return n;
}

}  // namespace

TEST(spsc_queue_basics) {
    SpscQueue<int, 4> q;
    int v = 0;
    CHECK(!q.pop(v));
    for (int i = 0; i < 4; ++i) CHECK(q.push(i));
    CHECK(!q.push(99));  // full
    CHECK_EQ(q.size(), 4u);
    for (int i = 0; i < 4; ++i) {
        REQUIRE(q.pop(v));
        CHECK_EQ(v, i);
    }
    CHECK(!q.pop(v));
    // Wrap-around.
    for (int round = 0; round < 10; ++round) {
        CHECK(q.push(round));
        REQUIRE(q.pop(v));
        CHECK_EQ(v, round);
    }
}

TEST(spsc_queue_two_threads_keep_order) {
    SpscQueue<uint64_t, 1024> q;
    constexpr uint64_t kCount = 500000;
    std::thread producer([&] {
        for (uint64_t i = 0; i < kCount;) {
            if (q.push(i)) ++i;
        }
    });
    uint64_t expected = 0;
    bool ordered = true;
    while (expected < kCount) {
        uint64_t v;
        if (q.pop(v)) {
            ordered &= v == expected;
            ++expected;
        }
    }
    producer.join();
    CHECK(ordered);
}

TEST(no_plan_outputs_silence) {
    RealtimeEngine rt;
    std::vector<float> l(300, 1.0f), r(300, 1.0f);
    float* out[2] = {l.data(), r.data()};
    rt.process(out, 2, 300);
    CHECK(std::all_of(l.begin(), l.end(), [](float x) { return x == 0.0f; }));
    CHECK(std::all_of(r.begin(), r.end(), [](float x) { return x == 0.0f; }));
    CHECK(!rt.trigger("imp", "trigger"));
}

TEST(live_trigger_matches_offline_render) {
    // Offline: event at frame 768 with event_id 7. Live: three silent 256-frame
    // blocks, then trigger(event_id 7) -> applied at the start of block 4.
    auto offline_project = project_from_text(mono_impact_project(
        "{}", R"([{"frame": 768, "target": {"node": "imp", "port": "trigger"}, "type": "trigger", "event_id": 7}])"));
    auto offline = sf_test::render(offline_project, 256);

    RealtimeEngine rt(default_registry(), 256);
    Diagnostics diags;
    REQUIRE(rt.load(project_from_text(mono_impact_project()), diags));
    auto head = pull(rt, 768, 256);
    CHECK(std::all_of(head.begin(), head.end(), [](float x) { return x == 0.0f; }));
    std::string err;
    REQUIRE(rt.trigger("imp", "trigger", 7, &err));
    auto tail = pull(rt, 9600 - 768, 256);
    head.insert(head.end(), tail.begin(), tail.end());
    double diff = 0.0;
    for (size_t i = 0; i < head.size(); ++i) diff = std::max(diff, std::fabs(double(head[i]) - offline.channels[0][i]));
    CHECK(diff < 1e-6);
    CHECK_EQ(rt.stats().commands_applied, 1u);
}

TEST(live_parameter_changes_pitch_without_rebuild) {
    RealtimeEngine rt(default_registry(), 256);
    Diagnostics diags;
    REQUIRE(rt.load(project_from_text(sine_project(200.0)), diags));
    auto a = pull(rt, 9600, 128);
    std::string err;
    REQUIRE(rt.set_parameter("osc", "frequency_hz", Json(800.0), &err));
    auto b = pull(rt, 9600, 128);
    CHECK(zero_crossings(b, 960, 9600) > 3 * zero_crossings(a, 960, 9600));
    CHECK_EQ(rt.stats().plan_swaps, 1u);  // only the initial load

    // Validation on the control thread.
    CHECK(!rt.set_parameter("osc", "nope", Json(1.0), &err));
    CHECK(!rt.set_parameter("ghost", "gain", Json(1.0), &err));
    CHECK(!rt.set_parameter("osc", "gain", Json("loud"), &err));
    REQUIRE(rt.load(project_from_text(mono_impact_project()), diags));
    CHECK(!rt.set_parameter("res", "mode_count", Json(4), &err));  // static
    CHECK(rt.set_parameter("res", "mode_model", Json("membrane"), &err));
    CHECK(!rt.trigger("res", "excitation_in", std::nullopt, &err));  // not an event port
}

TEST(hot_swap_switches_at_block_boundary_and_retires_old_plan) {
    RealtimeEngine rt(default_registry(), 256);
    Diagnostics diags;
    REQUIRE(rt.load(project_from_text(sine_project(200.0)), diags));
    auto a = pull(rt, 4800, 256);
    REQUIRE(rt.load(project_from_text(sine_project(1000.0)), diags));
    CHECK_EQ(rt.collect_garbage(), 0u);  // old plan still in use until the next block
    auto b = pull(rt, 4800, 256);
    CHECK(zero_crossings(b, 480, 4800) > 3 * zero_crossings(a, 480, 4800));
    CHECK_EQ(rt.stats().plan_swaps, 2u);
    CHECK_EQ(rt.collect_garbage(), 1u);

    // Loading twice before the audio thread runs: the unseen plan is freed
    // directly and only the latest one is swapped in.
    REQUIRE(rt.load(project_from_text(sine_project(300.0)), diags));
    REQUIRE(rt.load(project_from_text(sine_project(3000.0)), diags));
    auto c = pull(rt, 4800, 256);
    CHECK(zero_crossings(c, 480, 4800) > 2 * zero_crossings(b, 480, 4800));
    CHECK_EQ(rt.stats().plan_swaps, 3u);
    CHECK_EQ(rt.collect_garbage(), 1u);

    // Commands issued for an older generation are dropped, not misapplied.
    auto before = rt.stats().commands_dropped;
    REQUIRE(rt.set_parameter("osc", "gain", Json(0.0)));
    REQUIRE(rt.load(project_from_text(sine_project(500.0)), diags));
    pull(rt, 256, 256);
    CHECK_EQ(rt.stats().commands_dropped, before + 1);
}

TEST(invalid_project_keeps_current_plan) {
    RealtimeEngine rt(default_registry(), 256);
    Diagnostics diags;
    REQUIRE(rt.load(project_from_text(sine_project(440.0)), diags));
    auto bad = project_from_text(sine_project(440.0));
    bad.nodes[0].parameters.set("frequency_hz", Json(-5.0));
    Diagnostics bad_diags;
    CHECK(!rt.load(bad, bad_diags));
    CHECK(bad_diags.has_code("E_PARAM_RANGE"));
    auto x = pull(rt, 2400, 256);
    CHECK(sf_test::rms(x, 480, 2400) > 0.3);  // still playing the valid plan
}

TEST(channel_mapping_and_restart) {
    RealtimeEngine rt(default_registry(), 256);
    Diagnostics diags;
    REQUIRE(rt.load(project_from_text(sine_project(440.0, 2)), diags));
    std::vector<float> l(1000), r(1000), extra(1000, 1.0f);
    float* out3[3] = {l.data(), r.data(), extra.data()};
    rt.process(out3, 3, 1000);
    CHECK(sf_test::rms(l, 480, 1000) > 0.2);
    CHECK_NEAR(sf_test::rms(l, 0, 1000), sf_test::rms(r, 0, 1000), 1e-6);
    CHECK(std::all_of(extra.begin(), extra.end(), [](float v) { return v == 0.0f; }));
    // Mono host: first channel only.
    std::vector<float> mono(1000);
    float* out1[1] = {mono.data()};
    rt.process(out1, 1, 1000);
    CHECK(sf_test::rms(mono, 0, 1000) > 0.2);

    // Restart replays scheduled events from frame 0.
    REQUIRE(rt.load(project_from_text(mono_impact_project(
                        "{}", R"([{"frame": 0, "target": {"node": "imp", "port": "trigger"}, "type": "trigger"}])")),
                    diags));
    auto first = pull(rt, 4800, 256);
    auto silent = pull(rt, 48000, 256);
    CHECK(sf_test::rms(silent, 40000, 48000) < 1e-4);
    REQUIRE(rt.restart());
    auto again = pull(rt, 4800, 256);
    double diff = 0.0;
    for (size_t i = 0; i < first.size(); ++i) diff = std::max(diff, std::fabs(double(first[i]) - again[i]));
    CHECK(diff < 1e-6);
}

TEST(every_live_trigger_draws_macro_variation_again) {
    RealtimeEngine rt(default_registry(), 256);
    Diagnostics diags;
    REQUIRE(rt.load(project_from_text(varied_project()), diags));
    std::vector<std::vector<float>> hits;
    for (int i = 0; i < 12; ++i) {
        REQUIRE(rt.trigger("imp", "trigger"));
        hits.push_back(pull(rt, 24000, 256));
    }
    double sum = 0, sq = 0;
    for (size_t i = 0; i < hits.size(); ++i) {
        const double db = 20.0 * std::log10(peak(hits[i]));
        sum += db;
        sq += db * db;
        for (size_t j = 0; j < i; ++j) CHECK(difference(hits[i], hits[j]) > 0.01 * peak(hits[i]));
    }
    const double n = double(hits.size()), sd = std::sqrt(sq / n - sum * sum / (n * n));
    std::fprintf(stderr, "    level spread of 12 live hits: %.2f dB\n", sd);
    CHECK(sd > 0.5);

    // The draw belongs to (seed, event_id): it can be repeated, in any order.
    auto hit = [&](uint64_t id, uint32_t block) {
        rt.trigger("imp", "trigger", id);
        return pull(rt, 24000, block);
    };
    const auto a = hit(5, 256), b = hit(6, 256), a2 = hit(5, 256);
    CHECK(difference(a, b) > 1e-3);
    CHECK(difference(a, a2) < 1e-5);
    auto other = project_from_text(varied_project());
    other.seed = 10;
    REQUIRE(rt.load(other, diags));
    CHECK(difference(a, hit(5, 256)) > 1e-3);

    // Without variation the same plan repeats itself.
    REQUIRE(rt.load([&] {
        auto p = project_from_text(varied_project());
        for (auto& m : p.macros) m.variation = 0.0;
        return p;
    }(), diags));
    CHECK(difference(hit(5, 256), hit(6, 256)) < 1e-5);
}

TEST(triggers_inside_one_block_get_their_own_draw) {
    // Two hits queued before one block: the first keeps its own values.
    auto energy_of = [&](std::vector<uint64_t> ids, uint32_t block) {
        RealtimeEngine rt(default_registry(), 256);
        Diagnostics diags;
        auto p = project_from_text(varied_project());
        p.nodes[1].parameters.set("wet", Json(0.0));  // listen to the exciter pulse itself
        REQUIRE(rt.load(p, diags));
        for (uint64_t id : ids) REQUIRE(rt.trigger("imp", "trigger", id));
        return pull(rt, 4800, block);
    };
    const auto first = energy_of({5}, 256), second = energy_of({6}, 256), both = energy_of({5, 6}, 256);
    const double scale = peak(first);
    CHECK(difference(first, second) > 0.01 * scale);
    CHECK(first[0] != second[0]);
    CHECK_EQ(both[0], first[0]);                    // frame 0 belongs to the first hit alone
    CHECK(difference(both, first) > 0.01 * scale);  // the second one, a frame later, took over from there
    // One-frame blocks: the second hit waits for the next block, nothing is lost.
    CHECK(difference(both, energy_of({5, 6}, 1)) < 1e-6);
    CHECK(difference(both, energy_of({5, 6}, 3)) < 1e-6);
}

TEST(parameters_set_by_hand_are_not_varied) {
    RealtimeEngine rt(default_registry(), 256);
    Diagnostics diags;
    auto p = project_from_text(varied_project());
    p.find_macro("tone")->variation = 0.0;
    REQUIRE(rt.load(p, diags));
    REQUIRE(rt.set_parameter("imp", "energy", Json(0.8)));
    std::vector<double> peaks;
    for (int i = 0; i < 4; ++i) {
        rt.trigger("imp", "trigger");
        peaks.push_back(peak(pull(rt, 24000, 256)));
    }
    for (double v : peaks) CHECK_NEAR(v / peaks[0], 1.0, 1e-4);
}

TEST(static_targets_of_varied_macros_are_reported) {
    auto p = project_from_text(varied_project());
    p.bindings[1].target.parameter = "mode_count";
    p.bindings[1].transform = BindingTransform{};
    p.bindings[1].transform.scale = 8.0;
    p.bindings[1].transform.offset = 2.0;
    RealtimeEngine rt(default_registry(), 256);
    Diagnostics diags;
    REQUIRE(rt.load(p, diags));
    const Diagnostic* d = diags.find_code("I_VARIATION_STATIC");
    REQUIRE(d != nullptr);
    CHECK_EQ(d->field_path, std::string("macros.tone.variation"));
}

TEST(restart_takes_differ_and_take_zero_repeats) {
    auto p = project_from_text(varied_project(
        R"([{"frame": 960, "target": {"node": "imp", "port": "trigger"}, "type": "trigger", "jitter_ms": 5}])"));
    RealtimeEngine rt(default_registry(), 256);
    Diagnostics diags;
    REQUIRE(rt.load(p, diags));
    const auto first = pull(rt, 9600, 256);
    auto take = [&](uint64_t t) {
        REQUIRE(rt.restart(t));
        return pull(rt, 9600, 256);
    };
    const auto t1 = take(1), t2 = take(2);
    CHECK(difference(first, t1) > 1e-3);
    CHECK(difference(t1, t2) > 1e-3);
    CHECK(difference(t1, take(1)) == 0.0);
    CHECK(difference(first, take(0)) == 0.0);
}

TEST(non_finite_output_is_silenced_counted_and_recovers) {
    // faulty -> mix <- sine: only the faulty branch drops out.
    auto p = project_from_text(R"({
      "format": "sonoforge.soundgraph", "schema_version": "0.1.0", "engine_min_version": "0.1.0",
      "project_id": "f", "name": "f",
      "audio": {"sample_rate": 48000, "output_channels": 1, "max_block_frames": 256}, "seed": 1,
      "nodes": [
        {"id": "bad", "type": "test.faulty", "node_version": 1, "parameters": {"level": 0.25}},
        {"id": "good", "type": "sf.source.sine", "node_version": 1, "parameters": {"gain": 0.25}},
        {"id": "mix", "type": "sf.utility.mix", "node_version": 1, "parameters": {}},
        {"id": "room", "type": "sf.effect.room", "node_version": 1, "parameters": {"mix": 0.0}},
        {"id": "out", "type": "sf.io.output", "node_version": 1, "parameters": {}}
      ],
      "connections": [
        {"from": {"node": "bad", "port": "audio_out"}, "to": {"node": "mix", "port": "audio_in"}},
        {"from": {"node": "good", "port": "audio_out"}, "to": {"node": "mix", "port": "audio_in"}},
        {"from": {"node": "mix", "port": "audio_out"}, "to": {"node": "room", "port": "audio_in"}},
        {"from": {"node": "room", "port": "audio_out"}, "to": {"node": "out", "port": "audio_in"}}
      ]
    })");
    auto mean = [](const std::vector<float>& x) {
        double s = 0.0;
        for (float v : x) s += v;
        return s / double(x.size());
    };
    for (uint64_t id : {1u, 2u}) {  // Inf, NaN
        RealtimeEngine rt(faulty_registry(), 256);
        Diagnostics diags;
        REQUIRE(rt.load(p, diags));
        REQUIRE(rt.set_parameter("bad", "level", Json(0.5)));
        CHECK_NEAR(mean(pull(rt, 9600, 256)), 0.5, 0.01);
        CHECK_EQ(rt.stats().non_finite_resets, 0u);
        CHECK(rt.last_non_finite_node().empty());

        REQUIRE(rt.trigger("bad", "fault", id));
        const auto hit = pull(rt, 256, 256);
        CHECK(std::all_of(hit.begin(), hit.end(), [](float v) { return std::isfinite(v); }));
        CHECK_NEAR(mean(hit), 0.0, 0.1);           // the faulty branch is silent for this block ...
        CHECK(sf_test::rms(hit, 0, 256) > 0.1);    // ... the sine goes on
        CHECK_EQ(rt.stats().non_finite_resets, 1u);
        CHECK_EQ(rt.last_non_finite_node(), std::string("bad"));

        // Back from the next block on, with the value set by hand, not the initial one.
        CHECK_NEAR(mean(pull(rt, 9600, 256)), 0.5, 0.01);
        CHECK_EQ(rt.stats().non_finite_resets, 1u);
    }
    // Offline rendering still reports instead of hiding it.
    p.events.push_back(EventDefinition{100, {"bad", "fault"}, "trigger", 1, 0.0});
    Diagnostics diags;
    RenderOptions options;
    options.duration_frames = 4800;
    auto audio = render_project(p, faulty_registry(), options, diags);
    REQUIRE(audio.has_value());
    CHECK(audio->stats.non_finite > 0);
    CHECK(diags.has_code("E_RENDER_NON_FINITE"));
}

TEST(every_node_runs_and_resets_without_the_heap) {
    for (const auto* d : default_registry().all()) {
        auto node = d->factory(NodeCreateContext{1, 1});
        for (size_t i = 0; i < d->parameters.size(); ++i) {
            node->set_initial_parameter(static_cast<uint32_t>(i), d->parameters[i].default_value);
        }
        REQUIRE(node->prepare(48000.0, 256));
        std::vector<std::vector<float>> buffers;
        std::vector<std::vector<float*>> pointers;
        std::vector<ConstAudioBlockView> in;
        std::vector<AudioBlockView> out;
        for (const auto& port : d->ports) {
            if (port.kind != PortKind::Audio) continue;
            pointers.emplace_back();
            for (uint32_t c = 0; c < std::max(1u, port.channel_count); ++c) {
                buffers.emplace_back(256, 0.0f);
                pointers.back().push_back(buffers.back().data());
            }
        }
        size_t next = 0;
        for (const auto& port : d->ports) {
            if (port.kind != PortKind::Audio) continue;
            auto& ptrs = pointers[next++];
            const auto n = static_cast<uint32_t>(ptrs.size());
            if (port.is_input) in.push_back(ConstAudioBlockView{ptrs.data(), n, 256});
            else out.push_back(AudioBlockView{ptrs.data(), n, 256});
        }
        std::vector<ParameterEvent> params;
        for (size_t i = 0; i < d->parameters.size(); ++i) {
            const auto& pd = d->parameters[i];
            if (pd.update_rate == UpdateRate::Static || pd.rebuild_required) continue;
            params.push_back(ParameterEvent{static_cast<uint32_t>(i), 10, static_cast<float>(pd.default_value), 0});
        }
        const TriggerEvent trigger{0, 20, 7};
        ProcessContext ctx;
        ctx.frame_count = 256;
        ctx.parameter_events = params;
        ctx.trigger_events = std::span<const TriggerEvent>(&trigger, 1);
        NodeIO io;
        io.audio_inputs = in;
        io.audio_outputs = out;
        g_heap_calls = 0;
        g_count_heap = true;
        node->reset();
        for (int k = 0; k < 4; ++k) node->process(ctx, io);
        node->reset();
        g_count_heap = false;
        if (g_heap_calls != 0) sf_test::report(__FILE__, __LINE__, d->type + " uses the heap in process() / reset()");
    }
}

TEST(concurrent_control_and_audio_threads) {
    RealtimeEngine rt(default_registry(), 256);
    Diagnostics diags;
    REQUIRE(rt.load(project_from_text(mono_impact_project()), diags));
    std::atomic<bool> stop{false};
    std::atomic<bool> finite{true};
    std::thread audio([&] {
        std::vector<float> buf(200);
        float* ptr = buf.data();
        while (!stop.load(std::memory_order_relaxed)) {
            rt.process(&ptr, 1, 200);  // odd block size on purpose
            for (float v : buf) {
                if (!std::isfinite(v)) finite = false;
            }
        }
    });
    const auto a = project_from_text(mono_impact_project());
    const auto b = project_from_text(varied_project());
    for (int i = 0; i < 60; ++i) {
        Diagnostics d;
        REQUIRE(rt.load(i % 2 ? a : b, d));
        for (int k = 0; k < 20; ++k) {
            rt.trigger("imp", "trigger");
            rt.set_parameter("res", "decay_s", Json(0.1 + 0.01 * k));
        }
        if (i % 5 == 0) rt.restart(static_cast<uint64_t>(i));
        std::this_thread::sleep_for(std::chrono::microseconds(300));
    }
    stop = true;
    audio.join();
    rt.collect_garbage();
    CHECK(finite.load());
    const auto st = rt.stats();
    CHECK(st.plan_swaps >= 2);
    CHECK(st.commands_applied > 0);
    CHECK(st.frames_processed > 0);
}

SF_TEST_MAIN()
