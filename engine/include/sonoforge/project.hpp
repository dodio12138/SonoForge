#pragma once
// Sound Graph v0.1 project model (format "sonoforge.soundgraph").
// Loading performs *syntactic* checks (required fields, JSON types). Semantic
// checks (registry, ports, cycles, ranges, ...) live in validator.hpp.

#include <cstdint>
#include <optional>
#include <string>
#include <vector>

#include "sonoforge/diagnostics.hpp"
#include "sonoforge/json.hpp"

namespace sonoforge {

inline constexpr const char* kSoundGraphFormat = "sonoforge.soundgraph";

struct NodePortRef {
    std::string node;
    std::string port;
};

struct NodeParamRef {
    std::string node;
    std::string parameter;
};

struct AudioSettings {
    double sample_rate = 48000.0;
    uint32_t output_channels = 2;
    uint32_t max_block_frames = 256;
};

struct NodeInstance {
    std::string id;
    std::string type;
    int node_version = 1;
    bool enabled = true;
    Json parameters = Json::object();  // Raw values; preserved for unknown node types.
    Json ui;                           // Editor-only; never affects audio.
    Json extra = Json::object();       // Unknown fields, preserved on save.
};

struct Connection {
    NodePortRef from;
    NodePortRef to;
};

struct MacroDefinition {
    std::string id;
    std::string type = "float";        // float | int | bool | enum
    Json value;
    std::string label;
    std::optional<double> minimum;
    std::optional<double> maximum;
    std::vector<std::string> options;  // enum macros
    // Take-to-take variation of float macros, 0..0.5 of the macro's range:
    // the compiled value is value + N(0,1) * variation * (maximum - minimum),
    // clamped to [minimum, maximum], drawn from hash(project seed, macro id).
    // The real-time engine draws again for every live trigger (by event_id).
    double variation = 0.0;
    Json extra = Json::object();
};

struct BindingTransform {
    std::string kind = "linear";       // linear | clamped_linear | exponential | lookup | piecewise
    double scale = 1.0;
    double offset = 0.0;
    std::optional<double> minimum;     // clamped_linear (clamp) / exponential (range)
    std::optional<double> maximum;
    Json table;                        // lookup: object {option: value} or array
    // piecewise: breakpoints (x, y) with strictly increasing x; values outside
    // the first/last x are held. interpolation "linear" or "log" (geometric,
    // requires y > 0; suited to frequencies and times).
    std::vector<std::pair<double, double>> points;
    std::string interpolation = "linear";
};

struct Binding {
    std::string source;                // "macros.<id>"
    NodeParamRef target;
    BindingTransform transform;
};

struct AutomationPoint {
    int64_t frame = 0;
    double value = 0.0;
};

struct AutomationTrack {
    NodeParamRef target;
    std::string interpolation = "linear";  // step | linear
    std::vector<AutomationPoint> points;
};

struct EventDefinition {
    int64_t frame = 0;
    NodePortRef target;
    std::string type = "trigger";
    std::optional<uint64_t> event_id;
    // Timing variation: the trigger moves by a uniform offset within
    // +-jitter_ms, drawn from hash(project seed, event index); never earlier
    // than frame 0. Automation does not move with it.
    double jitter_ms = 0.0;
};

struct AssetReference {
    std::string id;
    std::string path;                  // Relative to the project's asset root.
    std::string sha256;                // Optional content hash.
};

// Optional top-level "render" object: explicit end-of-render condition.
struct RenderSettings {
    std::string mode = "tail";         // "tail" | "fixed"
    int64_t duration_frames = 0;       // fixed
    double tail_threshold_db = -90.0;  // tail: |x| below this counts as silence
    int64_t tail_hold_frames = 4800;   // tail: silence length that ends the render
    int64_t max_frames = 0;            // tail: hard cap (0 = 30 s at project rate)
};

struct Project {
    std::string format = kSoundGraphFormat;
    std::string schema_version = "0.1.0";
    std::string engine_min_version = "0.1.0";
    std::string project_id;
    std::string name;
    AudioSettings audio;
    uint64_t seed = 0;
    std::vector<NodeInstance> nodes;
    std::vector<Connection> connections;
    std::vector<MacroDefinition> macros;
    std::vector<Binding> bindings;
    std::vector<AutomationTrack> automation;
    std::vector<EventDefinition> events;
    std::vector<AssetReference> assets;
    std::optional<RenderSettings> render;
    Json metadata = Json::object();
    Json ui = Json::object();
    Json extra = Json::object();       // Unknown top-level fields, preserved.

    const NodeInstance* find_node(const std::string& id) const;
    MacroDefinition* find_macro(const std::string& id);
    const MacroDefinition* find_macro(const std::string& id) const;
};

// Parses a project document. Returns std::nullopt when the document cannot be
// interpreted at all (errors are always reported through `diags`).
std::optional<Project> project_from_json(const Json& doc, Diagnostics& diags);
std::optional<Project> load_project_file(const std::string& path, Diagnostics& diags);

Json project_to_json(const Project& project);
bool save_project_file(const Project& project, const std::string& path, Diagnostics& diags);

// Changes the project's sample rate and rescales everything that is stored in
// frames (events, automation points, render lengths), so timing in seconds is
// unchanged. Never set audio.sample_rate alone on a project that has events or
// automation. Automation points that would collapse onto the same frame are
// kept strictly increasing (at most a few frames late).
void set_project_sample_rate(Project& project, double sample_rate);

// "MAJOR.MINOR.PATCH" helpers.
struct SemVer {
    int major = 0;
    int minor = 0;
    int patch = 0;
    bool operator<(const SemVer& o) const;
    bool operator<=(const SemVer& o) const { return !(o < *this); }
};
std::optional<SemVer> parse_semver(const std::string& s);

}  // namespace sonoforge
