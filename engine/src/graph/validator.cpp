#include "sonoforge/validator.hpp"

#include <algorithm>
#include <cmath>
#include <map>
#include <queue>
#include <set>

#include "sonoforge/random.hpp"
#include "sonoforge/version.hpp"

namespace sonoforge {

SemVer engine_version() {
    return SemVer{SONOFORGE_VERSION_MAJOR, SONOFORGE_VERSION_MINOR, SONOFORGE_VERSION_PATCH};
}

std::string engine_version_string() {
    return SONOFORGE_VERSION_STRING;
}

double ResolvedAutomation::value_at(int64_t frame) const noexcept {
    if (points.empty()) return 0.0;
    if (frame <= points.front().frame) return points.front().value;
    if (frame >= points.back().frame) return points.back().value;
    // Binary search for the segment [i, i+1] containing frame.
    size_t lo = 0, hi = points.size() - 1;
    while (hi - lo > 1) {
        size_t mid = (lo + hi) / 2;
        if (points[mid].frame <= frame) lo = mid;
        else hi = mid;
    }
    const auto& a = points[lo];
    const auto& b = points[hi];
    if (step) return a.value;
    double t = static_cast<double>(frame - a.frame) / static_cast<double>(b.frame - a.frame);
    return a.value + (b.value - a.value) * t;
}

uint64_t ResolvedEvent::jittered_frame(uint64_t stream) const noexcept {
    if (jitter_frames == 0) return base_frame;
    Random r(stream);
    const double span = 2.0 * static_cast<double>(jitter_frames) + 1.0;
    const auto shift = std::min(static_cast<uint64_t>(r.next_unit() * span), 2 * jitter_frames);  // 0 .. 2 J
    const uint64_t shifted = base_frame + shift;
    return shifted > jitter_frames ? shifted - jitter_frames : 0;
}

double NumericTransform::eval(double x) const noexcept {
    switch (kind) {
        case Kind::Linear: return scale * x + offset;
        case Kind::ClampedLinear: {
            double y = scale * x + offset;
            if (minimum) y = std::max(y, *minimum);
            if (maximum) y = std::min(y, *maximum);
            return y;
        }
        case Kind::Exponential:
            // y = min * (max/min)^x  for x in [0, 1].
            return *minimum * std::pow(*maximum / *minimum, std::clamp(x, 0.0, 1.0));
        case Kind::Piecewise: break;
    }
    if (x <= points.front().first) return points.front().second;
    if (x >= points.back().first) return points.back().second;
    size_t i = 1;
    while (points[i].first < x) ++i;
    const auto& a = points[i - 1];
    const auto& b = points[i];
    const double u = (x - a.first) / (b.first - a.first);
    if (log_interpolation) return a.second * std::pow(b.second / a.second, u);
    return a.second + (b.second - a.second) * u;
}

double VariationTarget::value_for(double macro_value) const noexcept {
    double v = transform.eval(macro_value);
    if (type == ParameterType::Bool) return v >= 0.5 ? 1.0 : 0.0;
    if (type != ParameterType::Float) v = std::round(v);
    return std::clamp(v, minimum, maximum);
}

double ResolvedVariation::draw(uint64_t stream) const noexcept {
    Random r(stream);
    return std::clamp(value + r.next_gaussian() * sigma, minimum, maximum);
}

namespace {

constexpr uint64_t kMaxEventFrame = uint64_t{1} << 40;

std::string idx(const std::string& base, size_t i) {
    return base + "[" + std::to_string(i) + "]";
}

// Converts a JSON parameter value into the storage domain of `pd`.
std::optional<double> parameter_from_json(const ParameterDescriptor& pd, const Json& v, std::string& error) {
    switch (pd.type) {
        case ParameterType::Float:
            if (!v.is_number()) {
                error = "expected a number";
                return std::nullopt;
            }
            return v.as_double();
        case ParameterType::Int:
        case ParameterType::Seed:
            if (!v.is_integer()) {
                error = "expected an integer";
                return std::nullopt;
            }
            if (pd.type == ParameterType::Seed && v.as_int() < 0) {
                error = "seed must be a non-negative integer";
                return std::nullopt;
            }
            return static_cast<double>(v.as_int());
        case ParameterType::Bool:
            if (!v.is_bool()) {
                error = "expected a boolean";
                return std::nullopt;
            }
            return v.as_bool() ? 1.0 : 0.0;
        case ParameterType::Enum: {
            if (!v.is_string()) {
                error = "expected one of the enum option strings";
                return std::nullopt;
            }
            for (size_t i = 0; i < pd.enum_values.size(); ++i) {
                if (pd.enum_values[i] == v.as_string()) return static_cast<double>(i);
            }
            std::string opts;
            for (const auto& o : pd.enum_values) opts += (opts.empty() ? "" : ", ") + o;
            error = "unknown option '" + v.as_string() + "' (expected: " + opts + ")";
            return std::nullopt;
        }
    }
    error = "unsupported parameter type";
    return std::nullopt;
}

bool in_range(const ParameterDescriptor& pd, double v) {
    if (pd.type == ParameterType::Enum) return v >= 0 && v < static_cast<double>(pd.enum_values.size());
    if (pd.type == ParameterType::Bool) return v == 0.0 || v == 1.0;
    return v >= pd.min_value && v <= pd.max_value;
}

std::string range_text(const ParameterDescriptor& pd) {
    char buf[96];
    std::snprintf(buf, sizeof(buf), "[%g, %g]", pd.min_value, pd.max_value);
    return buf;
}

// Normalises a relative asset path lexically; rejects traversal and absolute paths.
bool asset_path_is_safe(const std::string& path, std::string& reason) {
    if (path.empty()) {
        reason = "path is empty";
        return false;
    }
    if (path.find('\0') != std::string::npos) {
        reason = "path contains a NUL byte";
        return false;
    }
    if (path.find('\\') != std::string::npos) {
        reason = "use '/' as the path separator";
        return false;
    }
    std::filesystem::path p(path);
    if (p.is_absolute() || p.has_root_name() || p.has_root_directory() || path.front() == '/') {
        reason = "absolute paths are not allowed";
        return false;
    }
    if (path.size() >= 2 && path[1] == ':') {
        reason = "drive-qualified paths are not allowed";
        return false;
    }
    for (const auto& part : p) {
        if (part == "..") {
            reason = "path escapes the asset root ('..')";
            return false;
        }
    }
    return true;
}

}  // namespace

std::optional<double> apply_binding_transform(const BindingTransform& t, const MacroDefinition& macro,
                                              std::string* error) {
    auto fail = [&](const std::string& msg) -> std::optional<double> {
        if (error) *error = msg;
        return std::nullopt;
    };
    if (t.kind == "lookup") {
        std::string key;
        if (macro.value.is_string()) key = macro.value.as_string();
        else if (macro.value.is_bool()) key = macro.value.as_bool() ? "true" : "false";
        else if (macro.value.is_integer()) key = std::to_string(macro.value.as_int());
        else return fail("lookup transform requires an enum, bool or integer macro");
        if (t.table.is_object()) {
            const Json* v = t.table.find(key);
            if (v == nullptr || !v->is_number()) return fail("lookup table has no numeric entry for '" + key + "'");
            return v->as_double();
        }
        if (t.table.is_array() && macro.value.is_integer()) {
            int64_t i = macro.value.as_int();
            const auto& a = t.table.as_array();
            if (i < 0 || static_cast<size_t>(i) >= a.size() || !a[static_cast<size_t>(i)].is_number())
                return fail("lookup index out of range");
            return a[static_cast<size_t>(i)].as_double();
        }
        return fail("lookup transform requires a 'table' object (or array for integer macros)");
    }

    double x;
    if (macro.value.is_number()) x = macro.value.as_double();
    else if (macro.value.is_bool()) x = macro.value.as_bool() ? 1.0 : 0.0;
    else return fail("transform '" + t.kind + "' requires a numeric macro value");
    const auto numeric = resolve_numeric_transform(t, error);
    if (!numeric) return std::nullopt;
    return numeric->eval(x);
}

std::optional<NumericTransform> resolve_numeric_transform(const BindingTransform& t, std::string* error) {
    auto fail = [&](const std::string& msg) -> std::optional<NumericTransform> {
        if (error) *error = msg;
        return std::nullopt;
    };
    NumericTransform out;
    out.scale = t.scale;
    out.offset = t.offset;
    out.minimum = t.minimum;
    out.maximum = t.maximum;
    if (t.kind == "linear") return out;
    if (t.kind == "clamped_linear") {
        out.kind = NumericTransform::Kind::ClampedLinear;
        return out;
    }
    if (t.kind == "piecewise") {
        const auto& pts = t.points;
        if (pts.size() < 2) return fail("piecewise transform needs at least 2 points");
        for (size_t i = 0; i < pts.size(); ++i) {
            if (!std::isfinite(pts[i].first) || !std::isfinite(pts[i].second))
                return fail("piecewise points must be finite");
            if (i > 0 && !(pts[i].first > pts[i - 1].first))
                return fail("piecewise point x values must be strictly increasing");
        }
        const bool log_interp = t.interpolation == "log";
        if (!log_interp && t.interpolation != "linear")
            return fail("piecewise interpolation must be 'linear' or 'log'");
        if (log_interp) {
            for (const auto& p : pts) {
                if (p.second <= 0.0) return fail("log interpolation requires positive y values");
            }
        }
        out.kind = NumericTransform::Kind::Piecewise;
        out.log_interpolation = log_interp;
        out.points = pts;
        return out;
    }
    if (t.kind == "exponential") {
        if (!t.minimum || !t.maximum) return fail("exponential transform requires 'minimum' and 'maximum'");
        if (*t.minimum <= 0.0 || *t.maximum <= 0.0) return fail("exponential transform range must be positive");
        out.kind = NumericTransform::Kind::Exponential;
        return out;
    }
    return fail("unknown transform kind '" + t.kind +
                "' (allowed: linear, clamped_linear, exponential, lookup, piecewise)");
}

bool set_macro_from_string(Project& project, const std::string& macro_id, const std::string& value,
                           std::string* error) {
    MacroDefinition* m = project.find_macro(macro_id);
    if (m == nullptr) {
        if (error) *error = "unknown macro '" + macro_id + "'";
        return false;
    }
    if (m->type == "enum") {
        m->value = Json(value);
        return true;
    }
    if (m->type == "bool") {
        if (value == "true" || value == "1") m->value = Json(true);
        else if (value == "false" || value == "0") m->value = Json(false);
        else {
            if (error) *error = "macro '" + macro_id + "' expects true/false";
            return false;
        }
        return true;
    }
    char* end = nullptr;
    double d = std::strtod(value.c_str(), &end);
    if (end == value.c_str() || *end != '\0' || !std::isfinite(d)) {
        if (error) *error = "macro '" + macro_id + "' expects a number";
        return false;
    }
    if (m->type == "int") m->value = Json(static_cast<int64_t>(std::llround(d)));
    else m->value = Json(d);
    return true;
}

ValidationResult validate_project(const Project& project, const NodeRegistry& registry,
                                  const ValidationOptions& options) {
    ValidationResult result;
    Diagnostics& diags = result.diagnostics;
    ResolvedGraph g;
    g.audio = project.audio;
    g.seed = project.seed;

    // ---- 1. Version checks ------------------------------------------------
    if (project.format != kSoundGraphFormat) {
        diags.error("E_FORMAT", "format must be '" + std::string(kSoundGraphFormat) + "' (got '" + project.format + "')",
                    "format");
    }
    if (auto sv = parse_semver(project.schema_version)) {
        if (sv->major != 0 || sv->minor != 1) {
            diags.error("E_SCHEMA_VERSION",
                        "unsupported schema_version " + project.schema_version + " (this engine reads 0.1.x)",
                        "schema_version");
        }
    } else {
        diags.error("E_SCHEMA_VERSION", "schema_version must be MAJOR.MINOR.PATCH", "schema_version");
    }
    if (auto ev = parse_semver(project.engine_min_version)) {
        if (engine_version() < *ev) {
            diags.error("E_ENGINE_VERSION",
                        "project requires engine >= " + project.engine_min_version + " (this is " +
                            engine_version_string() + ")",
                        "engine_min_version");
        }
    } else {
        diags.error("E_ENGINE_VERSION", "engine_min_version must be MAJOR.MINOR.PATCH", "engine_min_version");
    }

    // ---- audio settings ----------------------------------------------------
    if (!(project.audio.sample_rate >= 8000.0 && project.audio.sample_rate <= 384000.0)) {
        diags.error("E_AUDIO_SETTINGS", "sample_rate must be within [8000, 384000] Hz", "audio.sample_rate");
    }
    if (project.audio.output_channels < 1 || project.audio.output_channels > 2) {
        diags.error("E_AUDIO_SETTINGS", "V0.1 supports output_channels 1 or 2", "audio.output_channels");
    }
    if (project.audio.max_block_frames < 1 || project.audio.max_block_frames > 8192) {
        diags.error("E_AUDIO_SETTINGS", "max_block_frames must be within [1, 8192]", "audio.max_block_frames");
    }
    const double sr = project.audio.sample_rate;

    // ---- 2/3. Nodes: ids, registry, parameters ---------------------------------
    std::map<std::string, size_t> node_index;
    bool nodes_ok = true;
    for (size_t i = 0; i < project.nodes.size(); ++i) {
        const auto& n = project.nodes[i];
        std::string path = idx("nodes", i);
        if (n.id.empty()) {
            diags.error("E_NODE_ID", "node id must not be empty", path + ".id");
            nodes_ok = false;
            continue;
        }
        if (node_index.count(n.id) != 0) {
            diags.error("E_DUPLICATE_NODE_ID", "duplicate node id '" + n.id + "'", path + ".id", n.id);
            nodes_ok = false;
            continue;
        }
        const NodeDescriptor* desc = registry.find(n.type, n.node_version);
        if (desc == nullptr) {
            if (registry.has_type(n.type)) {
                diags.error("E_NODE_VERSION",
                            "node type '" + n.type + "' has no version " + std::to_string(n.node_version) +
                                " in this engine; the node is preserved but cannot be rendered",
                            path + ".node_version", n.id);
            } else {
                diags.error("E_UNKNOWN_NODE_TYPE",
                            "unknown node type '" + n.type +
                                "' (missing plugin?); the node is preserved but the graph cannot be rendered",
                            path + ".type", n.id);
            }
            nodes_ok = false;
            node_index[n.id] = SIZE_MAX;
            continue;
        }

        ResolvedNode rn;
        rn.project_index = i;
        rn.id = n.id;
        rn.descriptor = desc;
        rn.enabled = n.enabled;
        rn.seed = derive_node_seed(project.seed, n.id);
        rn.parameters.resize(desc->parameters.size());
        for (size_t p = 0; p < desc->parameters.size(); ++p) rn.parameters[p] = desc->parameters[p].default_value;

        if (n.parameters.is_object()) {
            for (const auto& [key, value] : n.parameters.as_object()) {
                std::string ppath = path + ".parameters." + key;
                auto pi = desc->parameter_index(key);
                if (!pi) {
                    diags.error("E_UNKNOWN_PARAMETER", "node type '" + n.type + "' has no parameter '" + key + "'",
                                ppath, n.id);
                    continue;
                }
                const auto& pd = desc->parameters[*pi];
                std::string err;
                auto v = parameter_from_json(pd, value, err);
                if (!v) {
                    diags.error("E_PARAM_TYPE", "parameter '" + key + "': " + err, ppath, n.id);
                    continue;
                }
                if (!in_range(pd, *v)) {
                    diags.error("E_PARAM_RANGE", "parameter '" + key + "' out of range " + range_text(pd), ppath,
                                n.id);
                    continue;
                }
                rn.parameters[*pi] = *v;
            }
        }
        node_index[n.id] = g.nodes.size();
        g.nodes.push_back(std::move(rn));
    }

    auto lookup_node = [&](const std::string& id, const std::string& path) -> std::optional<size_t> {
        auto it = node_index.find(id);
        if (it == node_index.end()) {
            diags.error("E_UNKNOWN_NODE", "reference to unknown node '" + id + "'", path);
            return std::nullopt;
        }
        if (it->second == SIZE_MAX) return std::nullopt;  // already reported (unknown type)
        return it->second;
    };
    auto port_channels = [&](const PortDescriptor& p) -> uint32_t {
        return p.channel_count == kProjectChannels ? project.audio.output_channels : p.channel_count;
    };

    // ---- Connections -----------------------------------------------------------
    std::map<std::pair<size_t, size_t>, size_t> input_use_count;  // (node, port) -> count
    for (size_t i = 0; i < project.connections.size(); ++i) {
        const auto& c = project.connections[i];
        std::string path = idx("connections", i);
        auto from = lookup_node(c.from.node, path + ".from.node");
        auto to = lookup_node(c.to.node, path + ".to.node");
        if (!from || !to) continue;
        const NodeDescriptor* fd = g.nodes[*from].descriptor;
        const NodeDescriptor* td = g.nodes[*to].descriptor;
        auto fp = fd->port_index(c.from.port);
        auto tp = td->port_index(c.to.port);
        bool ok = true;
        if (!fp) {
            diags.error("E_UNKNOWN_PORT", "node type '" + fd->type + "' has no port '" + c.from.port + "'",
                        path + ".from.port", c.from.node);
            ok = false;
        }
        if (!tp) {
            diags.error("E_UNKNOWN_PORT", "node type '" + td->type + "' has no port '" + c.to.port + "'",
                        path + ".to.port", c.to.node);
            ok = false;
        }
        if (!ok) continue;
        const auto& fpd = fd->ports[*fp];
        const auto& tpd = td->ports[*tp];
        if (fpd.is_input) {
            diags.error("E_PORT_DIRECTION", "'" + c.from.port + "' is an input port and cannot be a source",
                        path + ".from.port", c.from.node);
            ok = false;
        }
        if (!tpd.is_input) {
            diags.error("E_PORT_DIRECTION", "'" + c.to.port + "' is an output port and cannot be a destination",
                        path + ".to.port", c.to.node);
            ok = false;
        }
        if (!ok) continue;
        if (fpd.kind != tpd.kind) {
            diags.error("E_PORT_KIND_MISMATCH",
                        std::string("cannot connect ") + to_string(fpd.kind) + " output to " + to_string(tpd.kind) +
                            " input; insert an explicit conversion node",
                        path, c.to.node);
            continue;
        }
        if (fpd.kind == PortKind::Event) {
            diags.error("E_UNSUPPORTED_CONNECTION",
                        "event-to-event routing between nodes is not supported in V0.1; use project 'events'", path,
                        c.to.node);
            continue;
        }
        if (fpd.kind == PortKind::Audio && port_channels(fpd) != port_channels(tpd)) {
            diags.error("E_CHANNEL_MISMATCH",
                        "channel count mismatch (" + std::to_string(port_channels(fpd)) + " -> " +
                            std::to_string(port_channels(tpd)) +
                            "); V0.1 performs no implicit channel conversion (use sf.utility.mono_to_stereo)",
                        path, c.to.node);
            continue;
        }
        if (*from == *to) {
            diags.error("E_CYCLE", "node '" + c.from.node + "' is connected to itself (feedback is not supported)",
                        path, c.from.node);
            continue;
        }
        size_t& uses = input_use_count[{*to, *tp}];
        ++uses;
        if (uses > 1 && !tpd.multi_input) {
            diags.error("E_MULTIPLE_INPUTS",
                        "input '" + c.to.port + "' of node '" + c.to.node +
                            "' already has a connection; use sf.utility.mix to sum signals",
                        path + ".to", c.to.node);
            continue;
        }
        g.connections.push_back(ResolvedConnection{*from, *fp, *to, *tp});
    }

    // ---- Macros & bindings -----------------------------------------------------
    std::set<std::pair<size_t, size_t>> bound_targets;
    std::map<std::string, size_t> variation_of;  // macro id -> index in g.variations
    const uint64_t variation_seed = derive_seed(project.seed, hash_string("macro.variation"));
    for (const auto& m : project.macros) {
        std::string path = "macros." + m.id;
        if (m.type == "float" || m.type == "int") {
            if (!m.value.is_number() || (m.type == "int" && !m.value.is_integer())) {
                diags.error("E_MACRO_VALUE", "macro value must be a " + m.type, path + ".value");
                continue;
            }
            double v = m.value.as_double();
            if ((m.minimum && v < *m.minimum) || (m.maximum && v > *m.maximum)) {
                diags.error("E_MACRO_RANGE", "macro value outside its [minimum, maximum]", path + ".value");
            }
        } else if (m.type == "bool") {
            if (!m.value.is_bool()) diags.error("E_MACRO_VALUE", "macro value must be a boolean", path + ".value");
        } else if (m.type == "enum") {
            if (!m.value.is_string() ||
                std::find(m.options.begin(), m.options.end(), m.value.as_string()) == m.options.end()) {
                diags.error("E_MACRO_VALUE", "enum macro value must be one of its 'options'", path + ".value");
            }
        } else {
            diags.error("E_MACRO_TYPE", "macro type must be float, int, bool or enum", path + ".type");
        }
        if (m.variation == 0.0) continue;
        if (m.type != "float") {
            diags.error("E_MACRO_VARIATION",
                        "'variation' is only supported on float macros; macro '" + m.id + "' has type " + m.type,
                        path + ".variation");
            continue;
        }
        if (!(m.variation > 0.0 && m.variation <= 0.5)) {
            diags.error("E_MACRO_VARIATION", "macro variation must be within [0, 0.5] (fraction of maximum - minimum)",
                        path + ".variation");
            continue;
        }
        if (!m.minimum || !m.maximum || !(*m.maximum > *m.minimum)) {
            diags.error("E_MACRO_VARIATION",
                        "macro '" + m.id + "' needs 'minimum' < 'maximum' to use 'variation' (it is a fraction of that range)",
                        path + ".variation");
            continue;
        }
        ResolvedVariation rv;
        rv.macro_id = m.id;
        rv.seed = derive_seed(variation_seed, hash_string(m.id));
        rv.value = m.value.as_double();
        rv.minimum = *m.minimum;
        rv.maximum = *m.maximum;
        rv.sigma = m.variation * (*m.maximum - *m.minimum);
        rv.compiled_value = rv.draw(rv.seed);
        variation_of[m.id] = g.variations.size();
        g.variations.push_back(std::move(rv));
    }
    for (size_t i = 0; i < project.bindings.size(); ++i) {
        const auto& b = project.bindings[i];
        std::string path = idx("bindings", i);
        const std::string prefix = "macros.";
        if (b.source.rfind(prefix, 0) != 0) {
            diags.error("E_BINDING_SOURCE", "binding source must be 'macros.<id>'", path + ".source");
            continue;
        }
        const MacroDefinition* macro = project.find_macro(b.source.substr(prefix.size()));
        if (macro == nullptr) {
            diags.error("E_BINDING_SOURCE", "unknown macro '" + b.source + "'", path + ".source");
            continue;
        }
        auto ni = lookup_node(b.target.node, path + ".target.node");
        if (!ni) continue;
        auto& rn = g.nodes[*ni];
        auto pi = rn.descriptor->parameter_index(b.target.parameter);
        if (!pi) {
            diags.error("E_UNKNOWN_PARAMETER", "node '" + b.target.node + "' has no parameter '" + b.target.parameter + "'",
                        path + ".target.parameter", b.target.node);
            continue;
        }
        if (!bound_targets.insert({*ni, *pi}).second) {
            diags.error("E_BINDING_CONFLICT",
                        "parameter '" + b.target.node + "." + b.target.parameter +
                            "' is already driven by another binding (V0.1 rejects conflicting bindings)",
                        path + ".target", b.target.node);
            continue;
        }
        std::string err;
        const auto varied = variation_of.find(macro->id);
        std::optional<double> value;
        if (varied == variation_of.end()) {
            value = apply_binding_transform(b.transform, *macro, &err);
        } else {
            MacroDefinition drawn = *macro;
            drawn.value = Json(g.variations[varied->second].compiled_value);
            value = apply_binding_transform(b.transform, drawn, &err);
        }
        if (!value) {
            diags.error("E_BINDING_TRANSFORM", err, path + ".transform");
            continue;
        }
        if (!std::isfinite(*value)) {
            diags.error("E_BINDING_TRANSFORM", "transform produced a non-finite value", path + ".transform");
            continue;
        }
        const auto& pd = rn.descriptor->parameters[*pi];
        double v = *value;
        if (pd.type == ParameterType::Int || pd.type == ParameterType::Enum || pd.type == ParameterType::Seed) {
            v = std::round(v);
        } else if (pd.type == ParameterType::Bool) {
            v = v >= 0.5 ? 1.0 : 0.0;
        }
        if (!in_range(pd, v)) {
            double clamped = std::clamp(v, pd.min_value, pd.type == ParameterType::Enum
                                                             ? static_cast<double>(pd.enum_values.size() - 1)
                                                             : pd.max_value);
            // A random draw that leaves the range is expected; only the value
            // written in the project is worth a warning.
            const auto written = varied == variation_of.end() ? value : apply_binding_transform(b.transform, *macro, nullptr);
            if (written && !(*written >= pd.min_value && *written <= pd.max_value)) {
                diags.warning("W_BINDING_CLAMPED",
                              "binding result " + std::to_string(*written) + " clamped to parameter range " +
                                  range_text(pd),
                              path, b.target.node);
            }
            v = clamped;
        }
        rn.parameters[*pi] = v;
        if (varied != variation_of.end()) {
            auto& rv = g.variations[varied->second];
            if (pd.update_rate == UpdateRate::Static || pd.rebuild_required) {
                rv.static_targets.push_back(b.target.node + "." + pd.id);
            } else if (auto numeric = resolve_numeric_transform(b.transform, nullptr)) {
                const double hi = pd.type == ParameterType::Enum ? static_cast<double>(pd.enum_values.size() - 1)
                                                                 : pd.max_value;
                rv.targets.push_back(VariationTarget{*ni, static_cast<uint32_t>(*pi), pd.type, pd.min_value, hi,
                                                     std::move(*numeric)});
            }
        }
    }

    // ---- Automation ------------------------------------------------------------
    std::set<std::pair<size_t, size_t>> automated;
    for (size_t i = 0; i < project.automation.size(); ++i) {
        const auto& t = project.automation[i];
        std::string path = idx("automation", i);
        auto ni = lookup_node(t.target.node, path + ".target.node");
        if (!ni) continue;
        auto& rn = g.nodes[*ni];
        auto pi = rn.descriptor->parameter_index(t.target.parameter);
        if (!pi) {
            diags.error("E_UNKNOWN_PARAMETER", "node '" + t.target.node + "' has no parameter '" + t.target.parameter + "'",
                        path + ".target.parameter", t.target.node);
            continue;
        }
        const auto& pd = rn.descriptor->parameters[*pi];
        if (!pd.automatable || pd.update_rate == UpdateRate::Static || pd.rebuild_required) {
            diags.error("E_AUTOMATION_STATIC",
                        "parameter '" + pd.id + "' is static / not automatable; changing it requires a graph rebuild",
                        path + ".target.parameter", t.target.node);
            continue;
        }
        if (pd.type != ParameterType::Float) {
            diags.error("E_AUTOMATION_TYPE", "V0.1 automation supports float parameters only", path + ".target.parameter",
                        t.target.node);
            continue;
        }
        if (t.interpolation != "linear" && t.interpolation != "step") {
            diags.error("E_AUTOMATION_INTERPOLATION", "interpolation must be 'step' or 'linear'", path + ".interpolation");
            continue;
        }
        if (t.points.empty()) {
            diags.error("E_AUTOMATION_POINTS", "automation track needs at least one point", path + ".points");
            continue;
        }
        if (!automated.insert({*ni, *pi}).second) {
            diags.error("E_AUTOMATION_CONFLICT", "parameter already has an automation track", path + ".target");
            continue;
        }
        bool ok = true;
        for (size_t k = 0; k < t.points.size(); ++k) {
            std::string pp = idx(path + ".points", k);
            if (k > 0 && t.points[k].frame <= t.points[k - 1].frame) {
                diags.error("E_AUTOMATION_ORDER", "automation frames must be strictly increasing (V0.1)", pp + ".frame");
                ok = false;
            }
            if (!in_range(pd, t.points[k].value)) {
                diags.error("E_PARAM_RANGE", "automation value out of range " + range_text(pd), pp + ".value",
                            t.target.node);
                ok = false;
            }
        }
        if (!ok) continue;
        ResolvedAutomation ra;
        ra.node = *ni;
        ra.parameter_index = static_cast<uint32_t>(*pi);
        ra.step = t.interpolation == "step";
        ra.smoothing_frames = static_cast<uint32_t>(std::max(0L, std::lround(sr * pd.smoothing_ms / 1000.0)));
        ra.points = t.points;
        // Priority: initial value -> binding base value -> automation overrides.
        rn.parameters[*pi] = ra.value_at(0);
        g.automation.push_back(std::move(ra));
    }
    // Automation has priority over bindings, so live draws leave these alone.
    for (auto& rv : g.variations) {
        std::erase_if(rv.targets, [&](const VariationTarget& t) {
            return automated.count({t.node, static_cast<size_t>(t.parameter_index)}) != 0;
        });
    }

    // ---- Events ----------------------------------------------------------------
    const uint64_t jitter_seed = derive_seed(project.seed, hash_string("event.jitter"));
    std::set<uint64_t> explicit_ids;
    for (const auto& e : project.events) {
        if (e.event_id) explicit_ids.insert(*e.event_id);
    }
    for (size_t i = 0; i < project.events.size(); ++i) {
        const auto& e = project.events[i];
        std::string path = idx("events", i);
        if (e.type != "trigger") {
            diags.error("E_EVENT_TYPE", "V0.1 supports event type 'trigger' only", path + ".type");
            continue;
        }
        if (static_cast<uint64_t>(e.frame) > kMaxEventFrame) {
            diags.error("E_EVENT_FRAME", "event frame is unreasonably large", path + ".frame");
            continue;
        }
        if (!(e.jitter_ms >= 0.0) || !std::isfinite(e.jitter_ms)) {
            diags.error("E_EVENT_JITTER", "jitter_ms must be >= 0", path + ".jitter_ms");
            continue;
        }
        auto ni = lookup_node(e.target.node, path + ".target.node");
        if (!ni) continue;
        const auto* desc = g.nodes[*ni].descriptor;
        auto pi = desc->port_index(e.target.port);
        if (!pi) {
            diags.error("E_EVENT_TARGET", "node '" + e.target.node + "' has no port '" + e.target.port + "'",
                        path + ".target.port", e.target.node);
            continue;
        }
        const auto& pd = desc->ports[*pi];
        if (pd.kind != PortKind::Event || !pd.is_input) {
            diags.error("E_EVENT_TARGET", "port '" + e.target.port + "' is not an event input", path + ".target.port",
                        e.target.node);
            continue;
        }
        ResolvedEvent re;
        re.base_frame = static_cast<uint64_t>(e.frame);
        re.jitter_frames = static_cast<uint64_t>(
            std::min(std::floor(e.jitter_ms * sr / 1000.0), static_cast<double>(kMaxEventFrame)));
        re.jitter_seed = derive_seed(jitter_seed, i);
        re.frame = re.jittered_frame(re.jitter_seed);
        re.node = *ni;
        re.event_port_ordinal = desc->port_ordinal(*pi);
        if (e.event_id) {
            re.event_id = *e.event_id;
        } else {
            // Implicit ids: 1-based definition index, skipping explicitly used ids.
            uint64_t id = i + 1;
            while (explicit_ids.count(id) != 0) id += project.events.size();
            re.event_id = id;
        }
        re.order = i;
        g.events.push_back(re);
    }
    std::stable_sort(g.events.begin(), g.events.end(), [](const ResolvedEvent& a, const ResolvedEvent& b) {
        return a.frame < b.frame;
    });

    // ---- 4. Structure: output node, cycles, reachability --------------------------
    std::vector<size_t> outputs;
    for (size_t i = 0; i < g.nodes.size(); ++i) {
        if (g.nodes[i].descriptor->category == "io" && g.nodes[i].descriptor->type == "sf.io.output") outputs.push_back(i);
    }
    if (nodes_ok || !outputs.empty()) {
        if (outputs.empty()) {
            diags.error("E_OUTPUT_COUNT", "graph has no sf.io.output node", "nodes");
        } else if (outputs.size() > 1) {
            diags.error("E_OUTPUT_COUNT", "V0.1 requires exactly one sf.io.output node", "nodes",
                        g.nodes[outputs[1]].id);
        } else {
            g.output_node = outputs.front();
        }
    }

    // Kahn's algorithm over audio/control connections.
    const size_t n = g.nodes.size();
    std::vector<std::vector<size_t>> succ(n), pred(n);
    std::vector<size_t> indeg(n, 0);
    for (const auto& c : g.connections) {
        succ[c.from_node].push_back(c.to_node);
        pred[c.to_node].push_back(c.from_node);
        ++indeg[c.to_node];
    }
    std::priority_queue<size_t, std::vector<size_t>, std::greater<>> ready;  // deterministic order
    for (size_t i = 0; i < n; ++i) {
        if (indeg[i] == 0) ready.push(i);
    }
    while (!ready.empty()) {
        size_t v = ready.top();
        ready.pop();
        g.topological_order.push_back(v);
        for (size_t s : succ[v]) {
            if (--indeg[s] == 0) ready.push(s);
        }
    }
    if (g.topological_order.size() != n) {
        std::string members;
        for (size_t i = 0; i < n; ++i) {
            if (indeg[i] > 0) members += (members.empty() ? "" : ", ") + g.nodes[i].id;
        }
        diags.error("E_CYCLE",
                    "graph contains a cycle without delay (" + members +
                        "); feedback connections are not supported in V0.1",
                    "connections");
    }

    if (outputs.size() == 1) {
        std::vector<bool> reaches(n, false);
        std::vector<size_t> stack{outputs.front()};
        reaches[outputs.front()] = true;
        while (!stack.empty()) {
            size_t v = stack.back();
            stack.pop_back();
            for (size_t p : pred[v]) {
                if (!reaches[p]) {
                    reaches[p] = true;
                    stack.push_back(p);
                }
            }
        }
        for (size_t i = 0; i < n; ++i) {
            if (!reaches[i]) {
                diags.warning("W_UNREACHABLE_NODE", "node does not contribute to the output",
                              idx("nodes", g.nodes[i].project_index), g.nodes[i].id);
            }
        }
    }

    // ---- 5. Runtime constraints (per node) ---------------------------------------
    for (const auto& rn : g.nodes) {
        if (!rn.descriptor->validate) continue;
        NodeValidationContext ctx;
        ctx.sample_rate = sr;
        ctx.project_channels = project.audio.output_channels;
        ctx.node_id = rn.id;
        ctx.field_path = idx("nodes", rn.project_index);
        rn.descriptor->validate(*rn.descriptor, rn.parameters, ctx, diags);
    }

    // ---- 6. Assets ---------------------------------------------------------------
    std::set<std::string> asset_ids;
    for (size_t i = 0; i < project.assets.size(); ++i) {
        const auto& a = project.assets[i];
        std::string path = idx("assets", i);
        if (!asset_ids.insert(a.id).second) {
            diags.error("E_DUPLICATE_ASSET_ID", "duplicate asset id '" + a.id + "'", path + ".id");
        }
        std::string reason;
        if (!asset_path_is_safe(a.path, reason)) {
            diags.error("E_ASSET_PATH", "asset path rejected: " + reason, path + ".path");
            continue;
        }
        if (!options.asset_root.empty()) {
            std::error_code ec;
            auto root = std::filesystem::weakly_canonical(options.asset_root, ec);
            auto full = std::filesystem::weakly_canonical(options.asset_root / a.path, ec);
            auto rel = full.lexically_relative(root);
            if (ec || rel.empty() || *rel.begin() == "..") {
                diags.error("E_ASSET_PATH", "asset path resolves outside the asset root (symlink?)", path + ".path");
            } else if (!std::filesystem::exists(full)) {
                diags.error("E_ASSET_MISSING", "asset file not found: " + full.string(), path + ".path");
            }
        }
        if (!a.sha256.empty()) {
            diags.info("I_ASSET_HASH_UNVERIFIED", "sha256 verification is not implemented in V0.1", path + ".sha256");
        }
    }

    // ---- Render settings ---------------------------------------------------------
    ResolvedRender rr;
    rr.max_frames = static_cast<uint64_t>(std::llround(sr * 30.0));
    rr.tail_threshold = static_cast<float>(std::pow(10.0, -90.0 / 20.0));
    rr.tail_hold_frames = static_cast<uint64_t>(std::llround(sr * 0.1));
    if (project.render) {
        const auto& r = *project.render;
        if (r.mode == "fixed") {
            if (r.duration_frames <= 0) {
                diags.error("E_RENDER_SETTINGS", "fixed render mode requires duration_frames > 0",
                            "render.duration_frames");
            }
            rr.fixed = true;
            rr.duration_frames = static_cast<uint64_t>(std::max<int64_t>(r.duration_frames, 0));
        } else if (r.mode == "tail") {
            if (r.tail_threshold_db > 0.0 || r.tail_threshold_db < -200.0) {
                diags.error("E_RENDER_SETTINGS", "tail_threshold_db must be within [-200, 0]", "render.tail_threshold_db");
            }
            rr.tail_threshold = static_cast<float>(std::pow(10.0, r.tail_threshold_db / 20.0));
            rr.tail_hold_frames = static_cast<uint64_t>(r.tail_hold_frames);
            if (r.max_frames > 0) rr.max_frames = static_cast<uint64_t>(r.max_frames);
        } else {
            diags.error("E_RENDER_SETTINGS", "render.mode must be 'tail' or 'fixed'", "render.mode");
        }
    }
    g.render = rr;

    if (!diags.has_errors()) result.graph = std::move(g);
    return result;
}

}  // namespace sonoforge
