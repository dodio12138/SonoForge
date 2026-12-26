#pragma once
// Semantic validation of a Sound Graph project and resolution into a
// ResolvedGraph that the execution-plan compiler consumes.
//
// Validation stages (docs/soundgraph-schema.md, section "Validation"):
//   1. version   : format, schema_version, engine_min_version, node versions
//   2. reference : unique node ids, connection/event/automation/binding targets
//   3. type      : parameter types & ranges, port kinds, channel counts
//   4. structure : cycles, single output node, reachability
//   5. runtime   : Nyquist limits and other per-node constraints
//   6. resources : asset paths stay inside the asset root

#include <cstdint>
#include <filesystem>
#include <optional>
#include <string>
#include <vector>

#include "sonoforge/diagnostics.hpp"
#include "sonoforge/project.hpp"
#include "sonoforge/registry.hpp"

namespace sonoforge {

struct ResolvedNode {
    size_t project_index = 0;
    std::string id;
    const NodeDescriptor* descriptor = nullptr;
    bool enabled = true;
    ResolvedParameterValues parameters;  // Initial values (after bindings & automation@0).
    uint64_t seed = 0;                   // hash(project_seed, node_id)
};

struct ResolvedConnection {
    size_t from_node = 0;  // index into ResolvedGraph::nodes
    size_t from_port = 0;  // index into descriptor->ports
    size_t to_node = 0;
    size_t to_port = 0;
};

struct ResolvedEvent {
    uint64_t frame = 0;    // actual trigger frame (jitter applied)
    size_t node = 0;
    uint32_t event_port_ordinal = 0;
    uint64_t event_id = 0;
    size_t order = 0;  // definition order; tie-breaker for stable sorting
    uint64_t base_frame = 0;     // frame written in the project
    uint64_t jitter_frames = 0;  // jitter_ms in whole frames
    uint64_t jitter_seed = 0;    // hash(project_seed, event index)

    // Uniform integer offset in [-jitter_frames, +jitter_frames] drawn from
    // `stream`, clamped to frame 0. Real-time safe.
    uint64_t jittered_frame(uint64_t stream) const noexcept;
};

struct ResolvedAutomation {
    size_t node = 0;
    uint32_t parameter_index = 0;
    bool step = false;
    // Smoothing the node applies to manual changes of this parameter, in
    // frames; 0 = the node uses parameter values as they are.
    uint32_t smoothing_frames = 0;
    std::vector<AutomationPoint> points;  // strictly increasing frames
    double value_at(int64_t frame) const noexcept;
};

// Binding transform of a numeric macro in evaluated form: checked once, then
// eval() is allocation free (used on the audio thread for live variation).
struct NumericTransform {
    enum class Kind : uint8_t { Linear, ClampedLinear, Exponential, Piecewise };
    Kind kind = Kind::Linear;
    double scale = 1.0;
    double offset = 0.0;
    std::optional<double> minimum;
    std::optional<double> maximum;
    bool log_interpolation = false;
    std::vector<std::pair<double, double>> points;

    double eval(double x) const noexcept;
};

// One parameter driven by a macro with variation. Static parameters and
// automated ones are left out: they cannot follow live draws.
struct VariationTarget {
    size_t node = 0;
    uint32_t parameter_index = 0;
    ParameterType type = ParameterType::Float;
    double minimum = 0.0;   // parameter range
    double maximum = 1.0;
    NumericTransform transform;

    double value_for(double macro_value) const noexcept;  // rounded / clamped, storage domain
};

struct ResolvedVariation {
    std::string macro_id;
    uint64_t seed = 0;       // hash(project_seed, macro id)
    double value = 0.0;      // value written in the project
    double minimum = 0.0;
    double maximum = 1.0;
    double sigma = 0.0;      // variation * (maximum - minimum)
    double compiled_value = 0.0;  // the draw used for the initial parameters
    std::vector<VariationTarget> targets;
    std::vector<std::string> static_targets;  // "node.parameter": vary per compile only

    // value + N(0,1) * sigma, clamped to [minimum, maximum]. Real-time safe.
    double draw(uint64_t stream) const noexcept;
};

struct ResolvedRender {
    bool fixed = false;
    uint64_t duration_frames = 0;
    float tail_threshold = 0.0f;   // linear amplitude
    uint64_t tail_hold_frames = 0;
    uint64_t max_frames = 0;
};

struct ResolvedGraph {
    AudioSettings audio;
    uint64_t seed = 0;
    std::vector<ResolvedNode> nodes;
    std::vector<ResolvedConnection> connections;
    std::vector<size_t> topological_order;  // node indices
    size_t output_node = 0;
    std::vector<ResolvedEvent> events;      // sorted by (frame, order)
    std::vector<ResolvedAutomation> automation;
    std::vector<ResolvedVariation> variations;  // macros with variation > 0
    ResolvedRender render;
};

struct ValidationOptions {
    // Directory that asset paths are resolved against. When empty, only the
    // lexical path checks are performed (no existence check).
    std::filesystem::path asset_root;
};

struct ValidationResult {
    Diagnostics diagnostics;
    std::optional<ResolvedGraph> graph;  // present iff there are no errors
    bool ok() const noexcept { return graph.has_value(); }
};

ValidationResult validate_project(const Project& project, const NodeRegistry& registry,
                                  const ValidationOptions& options = {});

// Current engine version ("0.1.0").
SemVer engine_version();
std::string engine_version_string();

// Evaluates a binding transform. Exposed for tests and the CLI.
std::optional<double> apply_binding_transform(const BindingTransform& t, const MacroDefinition& macro,
                                              std::string* error);

// Checks a transform of a numeric macro and brings it into evaluated form
// (every kind except "lookup").
std::optional<NumericTransform> resolve_numeric_transform(const BindingTransform& t, std::string* error);

// Sets a macro value from a CLI-style string (number, bool or enum option).
bool set_macro_from_string(Project& project, const std::string& macro_id, const std::string& value,
                           std::string* error);

}  // namespace sonoforge
