#include "sonoforge/project.hpp"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <fstream>
#include <initializer_list>
#include <tuple>

namespace sonoforge {

bool SemVer::operator<(const SemVer& o) const {
    return std::tie(major, minor, patch) < std::tie(o.major, o.minor, o.patch);
}

std::optional<SemVer> parse_semver(const std::string& s) {
    SemVer v;
    char tail = 0;
    if (std::sscanf(s.c_str(), "%d.%d.%d%c", &v.major, &v.minor, &v.patch, &tail) != 3) return std::nullopt;
    if (v.major < 0 || v.minor < 0 || v.patch < 0) return std::nullopt;
    return v;
}

const NodeInstance* Project::find_node(const std::string& id) const {
    for (const auto& n : nodes) {
        if (n.id == id) return &n;
    }
    return nullptr;
}

MacroDefinition* Project::find_macro(const std::string& id) {
    for (auto& m : macros) {
        if (m.id == id) return &m;
    }
    return nullptr;
}

const MacroDefinition* Project::find_macro(const std::string& id) const {
    for (const auto& m : macros) {
        if (m.id == id) return &m;
    }
    return nullptr;
}

namespace {

// Small helper that reads typed fields from a JSON object and reports
// E_MISSING_FIELD / E_FIELD_TYPE diagnostics with precise field paths.
class Reader {
public:
    Reader(const Json& obj, std::string path, Diagnostics& diags) : obj_(obj), path_(std::move(path)), diags_(diags) {}

    std::string path(const std::string& key) const { return path_.empty() ? key : path_ + "." + key; }

    const Json* get(const std::string& key, bool required) {
        const Json* v = obj_.find(key);
        if (v == nullptr && required) diags_.error("E_MISSING_FIELD", "required field '" + key + "' is missing", path(key));
        return v;
    }

    bool type_error(const std::string& key, const char* expected) {
        diags_.error("E_FIELD_TYPE", "field '" + key + "' must be " + expected, path(key));
        return false;
    }

    bool read_string(const std::string& key, std::string& out, bool required) {
        const Json* v = get(key, required);
        if (v == nullptr) return !required;
        if (!v->is_string()) return type_error(key, "a string");
        out = v->as_string();
        return true;
    }

    bool read_bool(const std::string& key, bool& out, bool required) {
        const Json* v = get(key, required);
        if (v == nullptr) return !required;
        if (!v->is_bool()) return type_error(key, "a boolean");
        out = v->as_bool();
        return true;
    }

    bool read_number(const std::string& key, double& out, bool required) {
        const Json* v = get(key, required);
        if (v == nullptr) return !required;
        if (!v->is_number()) return type_error(key, "a number");
        out = v->as_double();
        return true;
    }

    bool read_optional_number(const std::string& key, std::optional<double>& out) {
        const Json* v = get(key, false);
        if (v == nullptr) return true;
        if (!v->is_number()) return type_error(key, "a number");
        out = v->as_double();
        return true;
    }

    bool read_int(const std::string& key, int64_t& out, bool required, int64_t min_value = INT64_MIN) {
        const Json* v = get(key, required);
        if (v == nullptr) return !required;
        if (!v->is_integer()) return type_error(key, "an integer");
        if (v->as_int() < min_value) {
            diags_.error("E_FIELD_RANGE", "field '" + key + "' must be >= " + std::to_string(min_value), path(key));
            return false;
        }
        out = v->as_int();
        return true;
    }

    const Json* read_array(const std::string& key, bool required) {
        const Json* v = get(key, required);
        if (v == nullptr) return nullptr;
        if (!v->is_array()) {
            type_error(key, "an array");
            return nullptr;
        }
        return v;
    }

    const Json* read_object(const std::string& key, bool required) {
        const Json* v = get(key, required);
        if (v == nullptr) return nullptr;
        if (!v->is_object()) {
            type_error(key, "an object");
            return nullptr;
        }
        return v;
    }

    // Collects keys not in `known` into `extra`, emitting a warning per key.
    void collect_unknown(std::initializer_list<const char*> known, Json& extra, bool warn) {
        for (const auto& [k, v] : obj_.as_object()) {
            bool found = false;
            for (const char* kk : known) {
                if (k == kk) {
                    found = true;
                    break;
                }
            }
            if (!found) {
                extra.set(k, v);
                if (warn) diags_.warning("W_UNKNOWN_FIELD", "unknown field '" + k + "' preserved but ignored", path(k));
            }
        }
    }

private:
    const Json& obj_;
    std::string path_;
    Diagnostics& diags_;
};

std::string index_path(const std::string& base, size_t i) {
    return base + "[" + std::to_string(i) + "]";
}

bool read_node_port_ref(const Json* v, const std::string& path, NodePortRef& out, Diagnostics& diags) {
    if (v == nullptr) return false;
    if (!v->is_object()) {
        diags.error("E_FIELD_TYPE", "endpoint must be an object {\"node\", \"port\"}", path);
        return false;
    }
    Reader r(*v, path, diags);
    bool ok = r.read_string("node", out.node, true);
    ok = r.read_string("port", out.port, true) && ok;
    return ok;
}

bool read_node_param_ref(const Json* v, const std::string& path, NodeParamRef& out, Diagnostics& diags) {
    if (v == nullptr) return false;
    if (!v->is_object()) {
        diags.error("E_FIELD_TYPE", "target must be an object {\"node\", \"parameter\"}", path);
        return false;
    }
    Reader r(*v, path, diags);
    bool ok = r.read_string("node", out.node, true);
    ok = r.read_string("parameter", out.parameter, true) && ok;
    return ok;
}

void read_nodes(Reader& top, Project& p, Diagnostics& diags) {
    const Json* arr = top.read_array("nodes", true);
    if (arr == nullptr) return;
    const auto& items = arr->as_array();
    for (size_t i = 0; i < items.size(); ++i) {
        std::string path = index_path("nodes", i);
        if (!items[i].is_object()) {
            diags.error("E_FIELD_TYPE", "node must be an object", path);
            continue;
        }
        Reader r(items[i], path, diags);
        NodeInstance n;
        bool ok = r.read_string("id", n.id, true);
        ok = r.read_string("type", n.type, true) && ok;
        int64_t version = 1;
        ok = r.read_int("node_version", version, true, 1) && ok;
        n.node_version = static_cast<int>(version);
        ok = r.read_bool("enabled", n.enabled, false) && ok;
        if (const Json* params = r.read_object("parameters", false)) n.parameters = *params;
        if (const Json* ui = r.get("ui", false)) n.ui = *ui;
        r.collect_unknown({"id", "type", "node_version", "enabled", "parameters", "ui"}, n.extra, true);
        if (ok) p.nodes.push_back(std::move(n));
    }
}

void read_connections(Reader& top, Project& p, Diagnostics& diags) {
    const Json* arr = top.read_array("connections", true);
    if (arr == nullptr) return;
    const auto& items = arr->as_array();
    for (size_t i = 0; i < items.size(); ++i) {
        std::string path = index_path("connections", i);
        if (!items[i].is_object()) {
            diags.error("E_FIELD_TYPE", "connection must be an object", path);
            continue;
        }
        Reader r(items[i], path, diags);
        Connection c;
        bool ok = read_node_port_ref(r.get("from", true), path + ".from", c.from, diags);
        ok = read_node_port_ref(r.get("to", true), path + ".to", c.to, diags) && ok;
        if (ok) p.connections.push_back(std::move(c));
    }
}

void read_macros(Reader& top, Project& p, Diagnostics& diags) {
    const Json* obj = top.read_object("macros", false);
    if (obj == nullptr) return;
    for (const auto& [id, def] : obj->as_object()) {
        std::string path = "macros." + id;
        MacroDefinition m;
        m.id = id;
        if (def.is_number()) {  // Shorthand: "macro": 0.7
            m.value = def;
            p.macros.push_back(std::move(m));
            continue;
        }
        if (!def.is_object()) {
            diags.error("E_FIELD_TYPE", "macro must be an object or a number", path);
            continue;
        }
        Reader r(def, path, diags);
        bool ok = r.read_string("type", m.type, false);
        if (const Json* v = r.get("value", true)) m.value = *v;
        else ok = false;
        ok = r.read_string("label", m.label, false) && ok;
        ok = r.read_optional_number("minimum", m.minimum) && ok;
        ok = r.read_optional_number("maximum", m.maximum) && ok;
        if (const Json* opts = r.read_array("options", false)) {
            for (const auto& o : opts->as_array()) {
                if (o.is_string()) m.options.push_back(o.as_string());
                else {
                    diags.error("E_FIELD_TYPE", "macro options must be strings", path + ".options");
                    ok = false;
                }
            }
        }
        ok = r.read_number("variation", m.variation, false) && ok;
        r.collect_unknown({"type", "value", "label", "minimum", "maximum", "options", "variation"}, m.extra, false);
        if (ok) p.macros.push_back(std::move(m));
    }
}

void read_bindings(Reader& top, Project& p, Diagnostics& diags) {
    const Json* arr = top.read_array("bindings", false);
    if (arr == nullptr) return;
    const auto& items = arr->as_array();
    for (size_t i = 0; i < items.size(); ++i) {
        std::string path = index_path("bindings", i);
        if (!items[i].is_object()) {
            diags.error("E_FIELD_TYPE", "binding must be an object", path);
            continue;
        }
        Reader r(items[i], path, diags);
        Binding b;
        bool ok = r.read_string("source", b.source, true);
        ok = read_node_param_ref(r.get("target", true), path + ".target", b.target, diags) && ok;
        if (const Json* t = r.read_object("transform", false)) {
            Reader tr(*t, path + ".transform", diags);
            ok = tr.read_string("kind", b.transform.kind, true) && ok;
            ok = tr.read_number("scale", b.transform.scale, false) && ok;
            ok = tr.read_number("offset", b.transform.offset, false) && ok;
            ok = tr.read_optional_number("minimum", b.transform.minimum) && ok;
            ok = tr.read_optional_number("maximum", b.transform.maximum) && ok;
            if (const Json* table = tr.get("table", false)) b.transform.table = *table;
            ok = tr.read_string("interpolation", b.transform.interpolation, false) && ok;
            if (const Json* pts = tr.read_array("points", false)) {
                const auto& pa = pts->as_array();
                for (size_t k = 0; k < pa.size(); ++k) {
                    const Json& pt = pa[k];
                    if (!pt.is_array() || pt.size() != 2 || !pt.as_array()[0].is_number() ||
                        !pt.as_array()[1].is_number()) {
                        diags.error("E_FIELD_TYPE", "piecewise point must be [x, y] numbers",
                                    index_path(path + ".transform.points", k));
                        ok = false;
                        continue;
                    }
                    b.transform.points.emplace_back(pt.as_array()[0].as_double(), pt.as_array()[1].as_double());
                }
            }
        }
        if (ok) p.bindings.push_back(std::move(b));
    }
}

void read_automation(Reader& top, Project& p, Diagnostics& diags) {
    const Json* arr = top.read_array("automation", false);
    if (arr == nullptr) return;
    const auto& items = arr->as_array();
    for (size_t i = 0; i < items.size(); ++i) {
        std::string path = index_path("automation", i);
        if (!items[i].is_object()) {
            diags.error("E_FIELD_TYPE", "automation track must be an object", path);
            continue;
        }
        Reader r(items[i], path, diags);
        AutomationTrack t;
        bool ok = read_node_param_ref(r.get("target", true), path + ".target", t.target, diags);
        ok = r.read_string("interpolation", t.interpolation, false) && ok;
        if (const Json* pts = r.read_array("points", true)) {
            const auto& pa = pts->as_array();
            for (size_t k = 0; k < pa.size(); ++k) {
                std::string pp = index_path(path + ".points", k);
                if (!pa[k].is_object()) {
                    diags.error("E_FIELD_TYPE", "automation point must be an object", pp);
                    ok = false;
                    continue;
                }
                Reader pr(pa[k], pp, diags);
                AutomationPoint pt;
                ok = pr.read_int("frame", pt.frame, true, 0) && ok;
                ok = pr.read_number("value", pt.value, true) && ok;
                t.points.push_back(pt);
            }
        } else {
            ok = false;
        }
        if (ok) p.automation.push_back(std::move(t));
    }
}

void read_events(Reader& top, Project& p, Diagnostics& diags) {
    const Json* arr = top.read_array("events", false);
    if (arr == nullptr) return;
    const auto& items = arr->as_array();
    for (size_t i = 0; i < items.size(); ++i) {
        std::string path = index_path("events", i);
        if (!items[i].is_object()) {
            diags.error("E_FIELD_TYPE", "event must be an object", path);
            continue;
        }
        Reader r(items[i], path, diags);
        EventDefinition e;
        bool ok = r.read_int("frame", e.frame, true, 0);
        ok = read_node_port_ref(r.get("target", true), path + ".target", e.target, diags) && ok;
        ok = r.read_string("type", e.type, true) && ok;
        int64_t event_id = 0;
        if (r.get("event_id", false) != nullptr) {
            if (r.read_int("event_id", event_id, false, 0)) e.event_id = static_cast<uint64_t>(event_id);
            else ok = false;
        }
        ok = r.read_number("jitter_ms", e.jitter_ms, false) && ok;
        if (ok) p.events.push_back(std::move(e));
    }
}

void read_assets(Reader& top, Project& p, Diagnostics& diags) {
    const Json* arr = top.read_array("assets", false);
    if (arr == nullptr) return;
    const auto& items = arr->as_array();
    for (size_t i = 0; i < items.size(); ++i) {
        std::string path = index_path("assets", i);
        if (!items[i].is_object()) {
            diags.error("E_FIELD_TYPE", "asset must be an object", path);
            continue;
        }
        Reader r(items[i], path, diags);
        AssetReference a;
        bool ok = r.read_string("id", a.id, true);
        ok = r.read_string("path", a.path, true) && ok;
        ok = r.read_string("sha256", a.sha256, false) && ok;
        if (ok) p.assets.push_back(std::move(a));
    }
}

void read_render(Reader& top, Project& p, Diagnostics& diags) {
    const Json* obj = top.read_object("render", false);
    if (obj == nullptr) return;
    Reader r(*obj, "render", diags);
    RenderSettings rs;
    bool ok = r.read_string("mode", rs.mode, true);
    ok = r.read_int("duration_frames", rs.duration_frames, false, 1) && ok;
    ok = r.read_number("tail_threshold_db", rs.tail_threshold_db, false) && ok;
    ok = r.read_int("tail_hold_frames", rs.tail_hold_frames, false, 1) && ok;
    ok = r.read_int("max_frames", rs.max_frames, false, 1) && ok;
    if (ok) p.render = rs;
}

}  // namespace

std::optional<Project> project_from_json(const Json& doc, Diagnostics& diags) {
    if (!doc.is_object()) {
        diags.error("E_FIELD_TYPE", "project document must be a JSON object");
        return std::nullopt;
    }
    Project p;
    Reader top(doc, "", diags);
    top.read_string("format", p.format, true);
    top.read_string("schema_version", p.schema_version, true);
    top.read_string("engine_min_version", p.engine_min_version, true);
    top.read_string("project_id", p.project_id, true);
    top.read_string("name", p.name, true);

    if (const Json* audio = top.read_object("audio", true)) {
        Reader ar(*audio, "audio", diags);
        ar.read_number("sample_rate", p.audio.sample_rate, true);
        int64_t channels = 2, block = 256;
        if (ar.read_int("output_channels", channels, true, 1)) p.audio.output_channels = static_cast<uint32_t>(channels);
        if (ar.read_int("max_block_frames", block, false, 1)) p.audio.max_block_frames = static_cast<uint32_t>(block);
    }
    int64_t seed = 0;
    if (top.read_int("seed", seed, true, 0)) p.seed = static_cast<uint64_t>(seed);

    read_nodes(top, p, diags);
    read_connections(top, p, diags);
    read_macros(top, p, diags);
    read_bindings(top, p, diags);
    read_automation(top, p, diags);
    read_events(top, p, diags);
    read_assets(top, p, diags);
    read_render(top, p, diags);
    if (const Json* m = top.read_object("metadata", false)) p.metadata = *m;
    if (const Json* u = top.read_object("ui", false)) p.ui = *u;
    top.collect_unknown({"format", "schema_version", "engine_min_version", "project_id", "name", "audio", "seed",
                         "nodes", "connections", "macros", "bindings", "automation", "events", "assets", "render",
                         "metadata", "ui"},
                        p.extra, true);
    return p;
}

std::optional<Project> load_project_file(const std::string& path, Diagnostics& diags) {
    JsonParseError err;
    auto doc = parse_json_file(path, &err);
    if (!doc) {
        std::string where = err.line > 0 ? " (line " + std::to_string(err.line) + ", column " +
                                               std::to_string(err.column) + ")"
                                         : "";
        diags.error("E_JSON_PARSE", err.message + where);
        return std::nullopt;
    }
    return project_from_json(*doc, diags);
}

namespace {
Json port_ref_json(const NodePortRef& r) {
    Json j = Json::object();
    j.set("node", r.node);
    j.set("port", r.port);
    return j;
}
Json param_ref_json(const NodeParamRef& r) {
    Json j = Json::object();
    j.set("node", r.node);
    j.set("parameter", r.parameter);
    return j;
}
void merge_extra(Json& j, const Json& extra) {
    if (!extra.is_object()) return;
    for (const auto& [k, v] : extra.as_object()) j.set(k, v);
}
}  // namespace

Json project_to_json(const Project& p) {
    Json j = Json::object();
    j.set("format", p.format);
    j.set("schema_version", p.schema_version);
    j.set("engine_min_version", p.engine_min_version);
    j.set("project_id", p.project_id);
    j.set("name", p.name);
    Json audio = Json::object();
    audio.set("sample_rate", p.audio.sample_rate == static_cast<double>(static_cast<int64_t>(p.audio.sample_rate))
                                 ? Json(static_cast<int64_t>(p.audio.sample_rate))
                                 : Json(p.audio.sample_rate));
    audio.set("output_channels", p.audio.output_channels);
    audio.set("max_block_frames", p.audio.max_block_frames);
    j.set("audio", std::move(audio));
    j.set("seed", p.seed);

    Json nodes = Json::array();
    for (const auto& n : p.nodes) {
        Json nj = Json::object();
        nj.set("id", n.id);
        nj.set("type", n.type);
        nj.set("node_version", n.node_version);
        nj.set("enabled", n.enabled);
        nj.set("parameters", n.parameters.is_object() ? n.parameters : Json::object());
        if (!n.ui.is_null()) nj.set("ui", n.ui);
        merge_extra(nj, n.extra);
        nodes.push_back(std::move(nj));
    }
    j.set("nodes", std::move(nodes));

    Json conns = Json::array();
    for (const auto& c : p.connections) {
        Json cj = Json::object();
        cj.set("from", port_ref_json(c.from));
        cj.set("to", port_ref_json(c.to));
        conns.push_back(std::move(cj));
    }
    j.set("connections", std::move(conns));

    Json macros = Json::object();
    for (const auto& m : p.macros) {
        Json mj = Json::object();
        mj.set("value", m.value);
        if (!m.label.empty()) mj.set("label", m.label);
        mj.set("type", m.type);
        if (m.minimum) mj.set("minimum", *m.minimum);
        if (m.maximum) mj.set("maximum", *m.maximum);
        if (!m.options.empty()) {
            Json opts = Json::array();
            for (const auto& o : m.options) opts.push_back(o);
            mj.set("options", std::move(opts));
        }
        if (m.variation != 0.0) mj.set("variation", m.variation);
        merge_extra(mj, m.extra);
        macros.set(m.id, std::move(mj));
    }
    j.set("macros", std::move(macros));

    Json bindings = Json::array();
    for (const auto& b : p.bindings) {
        Json bj = Json::object();
        bj.set("source", b.source);
        bj.set("target", param_ref_json(b.target));
        Json tj = Json::object();
        tj.set("kind", b.transform.kind);
        if (b.transform.kind == "linear" || b.transform.kind == "clamped_linear") {
            tj.set("scale", b.transform.scale);
            tj.set("offset", b.transform.offset);
        }
        if (b.transform.minimum) tj.set("minimum", *b.transform.minimum);
        if (b.transform.maximum) tj.set("maximum", *b.transform.maximum);
        if (!b.transform.table.is_null()) tj.set("table", b.transform.table);
        if (b.transform.kind == "piecewise") {
            tj.set("interpolation", b.transform.interpolation);
            Json pts = Json::array();
            for (const auto& [x, y] : b.transform.points) pts.push_back(Json(JsonArray{Json(x), Json(y)}));
            tj.set("points", std::move(pts));
        }
        bj.set("transform", std::move(tj));
        bindings.push_back(std::move(bj));
    }
    j.set("bindings", std::move(bindings));

    Json automation = Json::array();
    for (const auto& t : p.automation) {
        Json tj = Json::object();
        tj.set("target", param_ref_json(t.target));
        tj.set("interpolation", t.interpolation);
        Json pts = Json::array();
        for (const auto& pt : t.points) {
            Json pj = Json::object();
            pj.set("frame", pt.frame);
            pj.set("value", pt.value);
            pts.push_back(std::move(pj));
        }
        tj.set("points", std::move(pts));
        automation.push_back(std::move(tj));
    }
    j.set("automation", std::move(automation));

    Json events = Json::array();
    for (const auto& e : p.events) {
        Json ej = Json::object();
        ej.set("frame", e.frame);
        ej.set("target", port_ref_json(e.target));
        ej.set("type", e.type);
        if (e.event_id) ej.set("event_id", *e.event_id);
        if (e.jitter_ms != 0.0) ej.set("jitter_ms", e.jitter_ms);
        events.push_back(std::move(ej));
    }
    j.set("events", std::move(events));

    Json assets = Json::array();
    for (const auto& a : p.assets) {
        Json aj = Json::object();
        aj.set("id", a.id);
        aj.set("path", a.path);
        if (!a.sha256.empty()) aj.set("sha256", a.sha256);
        assets.push_back(std::move(aj));
    }
    j.set("assets", std::move(assets));

    if (p.render) {
        Json rj = Json::object();
        rj.set("mode", p.render->mode);
        if (p.render->mode == "fixed") {
            rj.set("duration_frames", p.render->duration_frames);
        } else {
            rj.set("tail_threshold_db", p.render->tail_threshold_db);
            rj.set("tail_hold_frames", p.render->tail_hold_frames);
            if (p.render->max_frames > 0) rj.set("max_frames", p.render->max_frames);
        }
        j.set("render", std::move(rj));
    }
    j.set("metadata", p.metadata);
    j.set("ui", p.ui);
    merge_extra(j, p.extra);
    return j;
}

void set_project_sample_rate(Project& project, double sample_rate) {
    const double old_rate = project.audio.sample_rate;
    project.audio.sample_rate = sample_rate;
    if (!(old_rate > 0.0) || !(sample_rate > 0.0) || old_rate == sample_rate) return;
    const double ratio = sample_rate / old_rate;
    const auto scale = [ratio](int64_t frame) {
        return static_cast<int64_t>(std::llround(static_cast<double>(frame) * ratio));
    };
    for (auto& e : project.events) e.frame = scale(e.frame);
    for (auto& track : project.automation) {
        // Only separate points that were distinct before: a track that was
        // already out of order stays invalid and is still reported.
        int64_t old_previous = 0;
        for (size_t i = 0; i < track.points.size(); ++i) {
            const int64_t old_frame = track.points[i].frame;
            int64_t frame = scale(old_frame);
            if (i > 0 && old_frame > old_previous) frame = std::max(frame, track.points[i - 1].frame + 1);
            track.points[i].frame = frame;
            old_previous = old_frame;
        }
    }
    if (project.render) {
        auto& r = *project.render;
        if (r.duration_frames > 0) r.duration_frames = std::max<int64_t>(1, scale(r.duration_frames));
        r.tail_hold_frames = std::max<int64_t>(1, scale(r.tail_hold_frames));
        if (r.max_frames > 0) r.max_frames = std::max<int64_t>(1, scale(r.max_frames));
    }
}

bool save_project_file(const Project& project, const std::string& path, Diagnostics& diags) {
    std::ofstream out(path, std::ios::binary | std::ios::trunc);
    if (!out) {
        diags.error("E_IO", "cannot open '" + path + "' for writing");
        return false;
    }
    out << project_to_json(project).dump(2) << "\n";
    if (!out) {
        diags.error("E_IO", "failed writing '" + path + "'");
        return false;
    }
    return true;
}

}  // namespace sonoforge
