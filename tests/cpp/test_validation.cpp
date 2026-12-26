// Loader / validator tests (docs/design §10.6, §13.1).

#include "test_helpers.hpp"

using namespace sonoforge;
using sf_test::project_from_text;
using sf_test::validate;

namespace {

// Builds a project document from fragments.
std::string doc(const std::string& nodes, const std::string& connections, const std::string& extra = "",
                int channels = 1, int sample_rate = 48000) {
    return std::string(R"({
      "format": "sonoforge.soundgraph", "schema_version": "0.1.0", "engine_min_version": "0.1.0",
      "project_id": "t", "name": "t",
      "audio": {"sample_rate": )") +
           std::to_string(sample_rate) + R"(, "output_channels": )" + std::to_string(channels) +
           R"(, "max_block_frames": 256},
      "seed": 1, "nodes": [)" + nodes + R"(], "connections": [)" + connections + "]" +
           (extra.empty() ? "" : ", " + extra) + "}";
}

std::string node(const std::string& id, const std::string& type, const std::string& params = "{}") {
    return R"({"id": ")" + id + R"(", "type": ")" + type + R"(", "node_version": 1, "parameters": )" + params + "}";
}

std::string conn(const std::string& fn, const std::string& fp, const std::string& tn, const std::string& tp) {
    return R"({"from": {"node": ")" + fn + R"(", "port": ")" + fp + R"("}, "to": {"node": ")" + tn +
           R"(", "port": ")" + tp + R"("}})";
}

const std::string kImpactChain = node("imp", "sf.excitation.impact") + "," + node("res", "sf.resonator.modal") + "," +
                                 node("out", "sf.io.output");
const std::string kImpactConns =
    conn("imp", "audio_out", "res", "excitation_in") + "," + conn("res", "audio_out", "out", "audio_in");

}  // namespace

TEST(valid_minimal_graph_passes) {
    auto r = validate(project_from_text(doc(kImpactChain, kImpactConns)));
    for (const auto& d : r.diagnostics.items()) std::fprintf(stderr, "    %s\n", d.to_string().c_str());
    CHECK(r.ok());
    REQUIRE(r.graph.has_value());
    CHECK_EQ(r.graph->topological_order.size(), 3u);
}

TEST(all_presets_and_examples_validate) {
    const auto files = sf_test::all_project_files();
    CHECK(files.size() >= 9);
    for (const auto& f : files) {
        auto r = validate(sf_test::load_preset(f));
        if (!r.ok()) {
            sf_test::report(__FILE__, __LINE__, "preset invalid: " + f);
            for (const auto& d : r.diagnostics.items()) std::fprintf(stderr, "    %s\n", d.to_string().c_str());
        }
    }
}

TEST(json_round_trip_keeps_acoustic_fields) {
    auto p = sf_test::load_preset("presets/metal_sword_impact.sfgraph.json");
    Json first = project_to_json(p);
    Diagnostics diags;
    auto reloaded = project_from_json(first, diags);
    REQUIRE(reloaded.has_value());
    CHECK(!diags.has_errors());
    Json second = project_to_json(*reloaded);
    CHECK(first == second);
    CHECK_EQ(first.dump(2), second.dump(2));
    // Acoustic content: identical render.
    auto a = sf_test::render(p);
    auto b = sf_test::render(*reloaded);
    CHECK_EQ(sf_test::max_abs_diff(a, b), 0.0);
}

TEST(port_kind_mismatch_audio_to_event_is_rejected) {
    std::string nodes = node("imp", "sf.excitation.impact") + "," + node("env", "sf.envelope.ad") + "," +
                        node("out", "sf.io.output");
    std::string conns = conn("imp", "audio_out", "env", "trigger") + "," + conn("env", "audio_out", "out", "audio_in");
    auto r = validate(project_from_text(doc(nodes, conns)));
    CHECK(!r.ok());
    const Diagnostic* d = r.diagnostics.find_code("E_PORT_KIND_MISMATCH");
    REQUIRE(d != nullptr);
    CHECK_EQ(d->field_path, std::string("connections[0]"));
    CHECK_EQ(d->node_id, std::string("env"));
}

TEST(cycle_without_delay_is_rejected) {
    std::string nodes = node("mix", "sf.utility.mix") + "," + node("flt", "sf.filter.svf") + "," +
                        node("out", "sf.io.output");
    std::string conns = conn("mix", "audio_out", "flt", "audio_in") + "," + conn("flt", "audio_out", "mix", "audio_in") +
                        "," + conn("flt", "audio_out", "out", "audio_in");
    auto r = validate(project_from_text(doc(nodes, conns)));
    CHECK(!r.ok());
    CHECK(r.diagnostics.has_code("E_CYCLE"));
}

TEST(self_connection_is_rejected) {
    std::string nodes = node("mix", "sf.utility.mix") + "," + node("out", "sf.io.output");
    std::string conns = conn("mix", "audio_out", "mix", "audio_in") + "," + conn("mix", "audio_out", "out", "audio_in");
    auto r = validate(project_from_text(doc(nodes, conns)));
    CHECK(r.diagnostics.has_code("E_CYCLE"));
}

TEST(second_connection_to_single_input_is_rejected) {
    std::string nodes = node("a", "sf.source.sine") + "," + node("b", "sf.source.sine") + "," +
                        node("out", "sf.io.output");
    std::string conns = conn("a", "audio_out", "out", "audio_in") + "," + conn("b", "audio_out", "out", "audio_in");
    auto r = validate(project_from_text(doc(nodes, conns)));
    CHECK(r.diagnostics.has_code("E_MULTIPLE_INPUTS"));
    // ... but a multi_input port (sf.utility.mix) accepts it.
    nodes += "," + node("mix", "sf.utility.mix");
    conns = conn("a", "audio_out", "mix", "audio_in") + "," + conn("b", "audio_out", "mix", "audio_in") + "," +
            conn("mix", "audio_out", "out", "audio_in");
    CHECK(validate(project_from_text(doc(nodes, conns))).ok());
}

TEST(channel_mismatch_requires_explicit_conversion) {
    // Mono resonator into a stereo output.
    auto r = validate(project_from_text(doc(kImpactChain, kImpactConns, "", 2)));
    CHECK(r.diagnostics.has_code("E_CHANNEL_MISMATCH"));
    // With mono_to_stereo it passes.
    std::string nodes = kImpactChain + "," + node("st", "sf.utility.mono_to_stereo");
    std::string conns = conn("imp", "audio_out", "res", "excitation_in") + "," +
                        conn("res", "audio_out", "st", "audio_in") + "," + conn("st", "audio_out", "out", "audio_in");
    CHECK(validate(project_from_text(doc(nodes, conns, "", 2))).ok());
}

TEST(unknown_node_type_is_reported_and_preserved) {
    std::string nodes = kImpactChain + "," + node("ghost", "vendor.unknown.thing", R"({"x": 42})");
    auto p = project_from_text(doc(nodes, kImpactConns));
    auto r = validate(p);
    const Diagnostic* d = r.diagnostics.find_code("E_UNKNOWN_NODE_TYPE");
    REQUIRE(d != nullptr);
    CHECK_EQ(d->node_id, std::string("ghost"));
    // Saving keeps the node and its raw parameters.
    Json saved = project_to_json(p);
    bool found = false;
    for (const auto& n : saved.find("nodes")->as_array()) {
        if (n.find("id")->as_string() == "ghost") {
            found = true;
            CHECK_EQ(n.find("parameters")->find("x")->as_int(), 42);
        }
    }
    CHECK(found);
}

TEST(duplicate_node_ids_are_rejected) {
    std::string nodes = kImpactChain + "," + node("res", "sf.filter.svf");
    CHECK(validate(project_from_text(doc(nodes, kImpactConns))).diagnostics.has_code("E_DUPLICATE_NODE_ID"));
}

TEST(parameter_type_and_range_errors_have_field_paths) {
    std::string nodes = node("imp", "sf.excitation.impact", R"({"energy": 1.5})") + "," +
                        node("res", "sf.resonator.modal", R"({"mode_count": 4.5, "mode_model": "glass"})") + "," +
                        node("out", "sf.io.output", R"({"nope": 1})");
    auto r = validate(project_from_text(doc(nodes, kImpactConns)));
    const Diagnostic* range = r.diagnostics.find_code("E_PARAM_RANGE");
    REQUIRE(range != nullptr);
    CHECK_EQ(range->field_path, std::string("nodes[0].parameters.energy"));
    size_t type_errors = 0;
    for (const auto& d : r.diagnostics.items()) type_errors += d.code == "E_PARAM_TYPE" ? 1 : 0;
    CHECK_EQ(type_errors, 2u);  // mode_count not integer, mode_model unknown option
    CHECK(r.diagnostics.has_code("E_UNKNOWN_PARAMETER"));
}

TEST(nyquist_constraints) {
    // 16 kHz project: fundamental 9 kHz is above 0.49 * sr.
    std::string nodes = node("imp", "sf.excitation.impact") + "," +
                        node("res", "sf.resonator.modal", R"({"fundamental_hz": 9000.0})") + "," +
                        node("out", "sf.io.output");
    CHECK(validate(project_from_text(doc(nodes, kImpactConns, "", 1, 16000))).diagnostics.has_code("E_NYQUIST"));
    // 3 kHz with 8 bar modes: upper modes are disabled with a warning.
    nodes = node("imp", "sf.excitation.impact") + "," +
            node("res", "sf.resonator.modal", R"({"fundamental_hz": 3000.0})") + "," + node("out", "sf.io.output");
    auto r = validate(project_from_text(doc(nodes, kImpactConns)));
    CHECK(r.ok());
    CHECK(r.diagnostics.has_code("W_MODES_ABOVE_NYQUIST"));
}

TEST(event_target_must_be_event_input) {
    auto bad = R"("events": [{"frame": 0, "target": {"node": "res", "port": "excitation_in"}, "type": "trigger"}])";
    CHECK(validate(project_from_text(doc(kImpactChain, kImpactConns, bad))).diagnostics.has_code("E_EVENT_TARGET"));
    auto missing = R"("events": [{"frame": 0, "target": {"node": "nobody", "port": "trigger"}, "type": "trigger"}])";
    CHECK(validate(project_from_text(doc(kImpactChain, kImpactConns, missing))).diagnostics.has_code("E_UNKNOWN_NODE"));
}

TEST(output_node_is_required_and_unique) {
    std::string nodes = node("a", "sf.source.sine");
    CHECK(validate(project_from_text(doc(nodes, ""))).diagnostics.has_code("E_OUTPUT_COUNT"));
    nodes = node("a", "sf.source.sine") + "," + node("o1", "sf.io.output") + "," + node("o2", "sf.io.output");
    CHECK(validate(project_from_text(doc(nodes, conn("a", "audio_out", "o1", "audio_in"))))
              .diagnostics.has_code("E_OUTPUT_COUNT"));
}

TEST(unreachable_node_is_a_warning) {
    std::string nodes = kImpactChain + "," + node("lonely", "sf.source.sine");
    auto r = validate(project_from_text(doc(nodes, kImpactConns)));
    CHECK(r.ok());
    CHECK(r.diagnostics.has_code("W_UNREACHABLE_NODE"));
}

TEST(version_checks) {
    std::string text = doc(kImpactChain, kImpactConns);
    auto p = project_from_text(text);
    p.schema_version = "0.2.0";
    CHECK(validate(p).diagnostics.has_code("E_SCHEMA_VERSION"));
    p = project_from_text(text);
    p.engine_min_version = "9.0.0";
    CHECK(validate(p).diagnostics.has_code("E_ENGINE_VERSION"));
    p = project_from_text(text);
    p.format = "procedural-audio.soundgraph";
    CHECK(validate(p).diagnostics.has_code("E_FORMAT"));
    p = project_from_text(text);
    p.nodes[1].node_version = 7;
    CHECK(validate(p).diagnostics.has_code("E_NODE_VERSION"));
}

TEST(missing_required_fields_are_reported) {
    auto doc_json = parse_json(R"({"format": "sonoforge.soundgraph", "nodes": [{"id": "x"}], "connections": []})");
    REQUIRE(doc_json.has_value());
    Diagnostics diags;
    project_from_json(*doc_json, diags);
    CHECK(diags.has_code("E_MISSING_FIELD"));
    bool node_type_missing = false;
    for (const auto& d : diags.items()) node_type_missing |= d.field_path == "nodes[0].type";
    CHECK(node_type_missing);
}

TEST(conflicting_bindings_are_rejected) {
    auto extra = R"(
      "macros": {"a": {"value": 0.5, "type": "float"}, "b": {"value": 0.5, "type": "float"}},
      "bindings": [
        {"source": "macros.a", "target": {"node": "imp", "parameter": "energy"}, "transform": {"kind": "linear"}},
        {"source": "macros.b", "target": {"node": "imp", "parameter": "energy"}, "transform": {"kind": "linear"}}
      ])";
    CHECK(validate(project_from_text(doc(kImpactChain, kImpactConns, extra))).diagnostics.has_code("E_BINDING_CONFLICT"));
}

TEST(binding_transforms) {
    MacroDefinition m;
    m.value = Json(0.5);
    BindingTransform t;
    t.kind = "linear";
    t.scale = 2.0;
    t.offset = 1.0;
    CHECK_NEAR(*apply_binding_transform(t, m, nullptr), 2.0, 1e-12);
    t.kind = "clamped_linear";
    t.maximum = 1.5;
    CHECK_NEAR(*apply_binding_transform(t, m, nullptr), 1.5, 1e-12);
    t = {};
    t.kind = "exponential";
    t.minimum = 100.0;
    t.maximum = 10000.0;
    CHECK_NEAR(*apply_binding_transform(t, m, nullptr), 1000.0, 1e-9);
    t.minimum = -1.0;
    CHECK(!apply_binding_transform(t, m, nullptr).has_value());
    MacroDefinition e;
    e.type = "enum";
    e.options = {"steel", "wood"};
    e.value = Json("wood");
    BindingTransform lookup;
    lookup.kind = "lookup";
    lookup.table = *parse_json(R"({"steel": 420.0, "wood": 180.0})");
    CHECK_NEAR(*apply_binding_transform(lookup, e, nullptr), 180.0, 0.0);
    BindingTransform code;
    code.kind = "javascript";
    std::string err;
    CHECK(!apply_binding_transform(code, m, &err).has_value());
    CHECK(!err.empty());
}

TEST(piecewise_transform) {
    MacroDefinition m;
    BindingTransform t;
    t.kind = "piecewise";
    t.points = {{0.0, 1.0}, {1.0, 3.0}, {3.0, 100.0}};
    auto at = [&](double x) {
        m.value = Json(x);
        return apply_binding_transform(t, m, nullptr);
    };
    CHECK_NEAR(*at(-5.0), 1.0, 0.0);      // held below the first point
    CHECK_NEAR(*at(0.5), 2.0, 1e-12);     // linear
    CHECK_NEAR(*at(1.0), 3.0, 0.0);       // exactly on a breakpoint
    CHECK_NEAR(*at(9.0), 100.0, 0.0);     // held above the last point
    t.points = {{0.0, 100.0}, {1.0, 10000.0}};
    t.interpolation = "log";
    CHECK_NEAR(*at(0.5), 1000.0, 1e-9);   // geometric midpoint

    std::string err;
    t.points = {{0.0, 1.0}};
    CHECK(!apply_binding_transform(t, m, &err).has_value());
    t.points = {{0.0, 1.0}, {0.0, 2.0}};
    CHECK(!apply_binding_transform(t, m, &err).has_value());
    t.points = {{0.0, -1.0}, {1.0, 2.0}};
    CHECK(!apply_binding_transform(t, m, &err).has_value());  // log needs y > 0
    t.interpolation = "cubic";
    t.points = {{0.0, 1.0}, {1.0, 2.0}};
    CHECK(!apply_binding_transform(t, m, &err).has_value());
}

TEST(piecewise_binding_round_trips_and_validates) {
    auto p = sf_test::load_preset("presets/material_impact.sfgraph.json");
    Json first = project_to_json(p);
    Diagnostics diags;
    auto again = project_from_json(first, diags);
    REQUIRE(again.has_value());
    CHECK(first == project_to_json(*again));
    // Material stops (UI metadata) survive the round trip.
    CHECK(first.find("macros")->find("material")->find("stops")->size() == 5u);

    auto bad = R"(
      "macros": {"m": {"value": 0.5, "type": "float"}},
      "bindings": [{"source": "macros.m", "target": {"node": "imp", "parameter": "energy"},
                    "transform": {"kind": "piecewise", "points": [[0, 0.1], [0, 0.9]]}}])";
    CHECK(validate(project_from_text(doc(kImpactChain, kImpactConns, bad))).diagnostics.has_code("E_BINDING_TRANSFORM"));
    auto malformed = R"(
      "macros": {"m": {"value": 0.5, "type": "float"}},
      "bindings": [{"source": "macros.m", "target": {"node": "imp", "parameter": "energy"},
                    "transform": {"kind": "piecewise", "points": [[0, 0.1], "x"]}}])";
    auto doc_json = parse_json(doc(kImpactChain, kImpactConns, malformed));
    REQUIRE(doc_json.has_value());
    Diagnostics d2;
    project_from_json(*doc_json, d2);
    CHECK(d2.has_code("E_FIELD_TYPE"));
}

TEST(binding_out_of_range_is_clamped_with_warning) {
    auto extra = R"(
      "macros": {"a": {"value": 1.0, "type": "float"}},
      "bindings": [{"source": "macros.a", "target": {"node": "imp", "parameter": "energy"},
                    "transform": {"kind": "linear", "scale": 3.0, "offset": 0.0}}])";
    auto r = validate(project_from_text(doc(kImpactChain, kImpactConns, extra)));
    CHECK(r.ok());
    CHECK(r.diagnostics.has_code("W_BINDING_CLAMPED"));
    REQUIRE(r.graph.has_value());
    CHECK_NEAR(r.graph->nodes[0].parameters[1], 1.0, 0.0);  // energy clamped to max
}

TEST(macro_variation_rules) {
    auto check = [&](const std::string& macro) {
        auto extra = R"("macros": {"m": )" + macro + "}";
        return validate(project_from_text(doc(kImpactChain, kImpactConns, extra)));
    };
    CHECK(check(R"({"type": "float", "value": 0.5, "minimum": 0, "maximum": 1, "variation": 0.5})").ok());
    CHECK(check(R"({"type": "int", "value": 1, "variation": 0})").ok());  // 0 = off, any type
    for (const char* bad : {
             R"({"type": "int", "value": 1, "minimum": 0, "maximum": 4, "variation": 0.1})",
             R"({"type": "bool", "value": true, "variation": 0.1})",
             R"({"type": "enum", "value": "a", "options": ["a", "b"], "variation": 0.1})",
             R"({"type": "float", "value": 0.5, "minimum": 0, "maximum": 1, "variation": 0.51})",
             R"({"type": "float", "value": 0.5, "minimum": 0, "maximum": 1, "variation": -0.1})",
             R"({"type": "float", "value": 0.5, "minimum": 0, "variation": 0.1})",
             R"({"type": "float", "value": 0.5, "variation": 0.1})",
             R"({"type": "float", "value": 1, "minimum": 1, "maximum": 1, "variation": 0.1})"}) {
        auto r = check(bad);
        CHECK(!r.ok());
        const Diagnostic* d = r.diagnostics.find_code("E_MACRO_VARIATION");
        if (d == nullptr) {
            sf_test::report(__FILE__, __LINE__, std::string("accepted: ") + bad);
            continue;
        }
        CHECK_EQ(d->field_path, std::string("macros.m.variation"));
    }
    // The message names the reason.
    auto r = check(R"({"type": "int", "value": 1, "minimum": 0, "maximum": 4, "variation": 0.1})");
    CHECK(r.diagnostics.find_code("E_MACRO_VARIATION")->message.find("int") != std::string::npos);

    auto text = parse_json(doc(kImpactChain, kImpactConns,
                               R"("macros": {"m": {"type": "float", "value": 0.5, "variation": "a lot"}})"));
    REQUIRE(text.has_value());
    Diagnostics diags;
    project_from_json(*text, diags);
    const Diagnostic* d = diags.find_code("E_FIELD_TYPE");
    REQUIRE(d != nullptr);
    CHECK_EQ(d->field_path, std::string("macros.m.variation"));
}

TEST(event_jitter_rules) {
    auto event = [&](const std::string& jitter) {
        return doc(kImpactChain, kImpactConns,
                   R"("events": [{"frame": 10, "target": {"node": "imp", "port": "trigger"}, "type": "trigger", "jitter_ms": )" +
                       jitter + "}]");
    };
    CHECK(validate(project_from_text(event("0"))).ok());
    CHECK(validate(project_from_text(event("2.5"))).ok());
    CHECK(validate(project_from_text(event("1e300"))).ok());  // silly, but no overflow
    auto r = validate(project_from_text(event("-1")));
    const Diagnostic* d = r.diagnostics.find_code("E_EVENT_JITTER");
    REQUIRE(d != nullptr);
    CHECK_EQ(d->field_path, std::string("events[0].jitter_ms"));
    auto text = parse_json(event("true"));
    REQUIRE(text.has_value());
    Diagnostics diags;
    project_from_json(*text, diags);
    CHECK(diags.has_code("E_FIELD_TYPE"));
}

TEST(variation_fields_round_trip) {
    auto extra = R"(
      "macros": {"m": {"type": "float", "value": 0.5, "minimum": 0, "maximum": 1, "variation": 0.12}},
      "events": [{"frame": 10, "target": {"node": "imp", "port": "trigger"}, "type": "trigger", "jitter_ms": 2.5},
                 {"frame": 20, "target": {"node": "imp", "port": "trigger"}, "type": "trigger"}])";
    auto p = project_from_text(doc(kImpactChain, kImpactConns, extra));
    CHECK_EQ(p.macros[0].variation, 0.12);
    CHECK_EQ(p.events[0].jitter_ms, 2.5);
    const Json saved = project_to_json(p);
    CHECK_EQ(saved.find("macros")->find("m")->find("variation")->as_double(), 0.12);
    CHECK_EQ(saved.find("events")->as_array()[0].find("jitter_ms")->as_double(), 2.5);
    CHECK(saved.find("events")->as_array()[1].find("jitter_ms") == nullptr);
    Diagnostics diags;
    auto again = project_from_json(saved, diags);
    REQUIRE(again.has_value());
    CHECK(diags.empty());
    CHECK(project_to_json(*again) == saved);
}

TEST(variation_draws_do_not_warn_about_clamping) {
    // energy = 2 m with m = 0.45 +- 0.2: many draws leave [0, 1], the written value does not.
    auto extra = R"(
      "macros": {"m": {"type": "float", "value": 0.45, "minimum": 0, "maximum": 1, "variation": 0.2}},
      "bindings": [{"source": "macros.m", "target": {"node": "imp", "parameter": "energy"},
                    "transform": {"kind": "linear", "scale": 2.0, "offset": 0.0}}])";
    auto p = project_from_text(doc(kImpactChain, kImpactConns, extra));
    int clamped = 0;
    for (uint64_t s = 0; s < 50; ++s) {
        p.seed = s;
        auto r = validate(p);
        CHECK(!r.diagnostics.has_code("W_BINDING_CLAMPED"));
        REQUIRE(r.graph.has_value());
        clamped += r.graph->nodes[0].parameters[1] == 1.0 ? 1 : 0;
    }
    CHECK(clamped > 5);
}

TEST(automation_rules) {
    auto static_param = R"("automation": [{"target": {"node": "res", "parameter": "mode_count"},
                            "interpolation": "linear", "points": [{"frame": 0, "value": 4}]}])";
    CHECK(validate(project_from_text(doc(kImpactChain, kImpactConns, static_param)))
              .diagnostics.has_code("E_AUTOMATION_STATIC"));
    auto unordered = R"("automation": [{"target": {"node": "res", "parameter": "wet"}, "interpolation": "linear",
                         "points": [{"frame": 100, "value": 0.2}, {"frame": 100, "value": 0.8}]}])";
    CHECK(validate(project_from_text(doc(kImpactChain, kImpactConns, unordered)))
              .diagnostics.has_code("E_AUTOMATION_ORDER"));
    auto bad_interp = R"("automation": [{"target": {"node": "res", "parameter": "wet"}, "interpolation": "cubic",
                          "points": [{"frame": 0, "value": 0.2}]}])";
    CHECK(validate(project_from_text(doc(kImpactChain, kImpactConns, bad_interp)))
              .diagnostics.has_code("E_AUTOMATION_INTERPOLATION"));
}

TEST(asset_path_traversal_is_rejected) {
    for (const char* path : {"../secret.wav", "samples/../../etc/passwd", "/etc/passwd", "C:/x.wav", "a\\\\b.wav"}) {
        auto extra = std::string(R"("assets": [{"id": "s", "path": ")") + path + R"("}])";
        auto r = validate(project_from_text(doc(kImpactChain, kImpactConns, extra)));
        if (!r.diagnostics.has_code("E_ASSET_PATH")) {
            sf_test::report(__FILE__, __LINE__, std::string("asset path accepted: ") + path);
        }
    }
    auto ok = R"("assets": [{"id": "s", "path": "samples/hit.wav"}])";
    CHECK(validate(project_from_text(doc(kImpactChain, kImpactConns, ok))).ok());
}

TEST(render_settings_validation) {
    auto bad = R"("render": {"mode": "fixed"})";
    CHECK(validate(project_from_text(doc(kImpactChain, kImpactConns, bad))).diagnostics.has_code("E_RENDER_SETTINGS"));
    auto weird = R"("render": {"mode": "forever"})";
    CHECK(validate(project_from_text(doc(kImpactChain, kImpactConns, weird))).diagnostics.has_code("E_RENDER_SETTINGS"));
}

TEST(set_macro_from_string_parses_values) {
    auto p = sf_test::load_preset("presets/metal_sword_impact.sfgraph.json");
    std::string err;
    CHECK(set_macro_from_string(p, "impact_energy", "0.25", &err));
    CHECK_NEAR(p.find_macro("impact_energy")->value.as_double(), 0.25, 0.0);
    CHECK(!set_macro_from_string(p, "impact_energy", "loud", &err));
    CHECK(!set_macro_from_string(p, "no_such_macro", "1", &err));
}

SF_TEST_MAIN()
