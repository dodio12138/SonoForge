#include "sonoforge/registry.hpp"

namespace sonoforge {

const char* to_string(PortKind k) noexcept {
    switch (k) {
        case PortKind::Audio: return "audio";
        case PortKind::Control: return "control";
        case PortKind::Event: return "event";
    }
    return "audio";
}

const char* to_string(UpdateRate r) noexcept {
    switch (r) {
        case UpdateRate::Static: return "static";
        case UpdateRate::Block: return "block";
        case UpdateRate::Sample: return "sample";
    }
    return "block";
}

const char* to_string(ParameterType t) noexcept {
    switch (t) {
        case ParameterType::Float: return "float";
        case ParameterType::Int: return "int";
        case ParameterType::Bool: return "bool";
        case ParameterType::Enum: return "enum";
        case ParameterType::Seed: return "seed";
    }
    return "float";
}

Json ParameterDescriptor::to_json() const {
    Json j = Json::object();
    j.set("id", id);
    j.set("label", label);
    if (!description.empty()) j.set("description", description);
    j.set("type", to_string(type));
    if (!unit.empty()) j.set("unit", unit);
    if (type == ParameterType::Enum) {
        Json values = Json::array();
        for (const auto& v : enum_values) values.push_back(v);
        j.set("enum_values", std::move(values));
        size_t idx = static_cast<size_t>(default_value);
        j.set("default", idx < enum_values.size() ? Json(enum_values[idx]) : Json(nullptr));
    } else if (type == ParameterType::Bool) {
        j.set("default", default_value != 0.0);
    } else if (type == ParameterType::Int || type == ParameterType::Seed) {
        j.set("default", static_cast<int64_t>(default_value));
        j.set("minimum", static_cast<int64_t>(min_value));
        j.set("maximum", static_cast<int64_t>(max_value));
    } else {
        j.set("default", default_value);
        j.set("minimum", min_value);
        j.set("maximum", max_value);
        if (step > 0.0) j.set("step", step);
        j.set("display_mapping", display_mapping);
    }
    j.set("update_rate", to_string(update_rate));
    if (smoothing_ms > 0.0) j.set("smoothing_ms", smoothing_ms);
    j.set("automatable", automatable);
    j.set("rebuild_required", rebuild_required);
    return j;
}

Json PortDescriptor::to_json() const {
    Json j = Json::object();
    j.set("id", id);
    j.set("kind", to_string(kind));
    j.set("direction", is_input ? "input" : "output");
    if (kind == PortKind::Audio) {
        j.set("channels", channel_count == kProjectChannels ? Json("project") : Json(channel_count));
    }
    if (multi_input) j.set("multi_input", true);
    if (!description.empty()) j.set("description", description);
    return j;
}

std::optional<size_t> NodeDescriptor::parameter_index(const std::string& id) const {
    for (size_t i = 0; i < parameters.size(); ++i) {
        if (parameters[i].id == id) return i;
    }
    return std::nullopt;
}

std::optional<size_t> NodeDescriptor::port_index(const std::string& id) const {
    for (size_t i = 0; i < ports.size(); ++i) {
        if (ports[i].id == id) return i;
    }
    return std::nullopt;
}

const PortDescriptor* NodeDescriptor::find_port(const std::string& id) const {
    auto idx = port_index(id);
    return idx ? &ports[*idx] : nullptr;
}

uint32_t NodeDescriptor::port_ordinal(size_t index) const {
    uint32_t ordinal = 0;
    const auto& target = ports.at(index);
    for (size_t i = 0; i < index; ++i) {
        if (ports[i].kind == target.kind && ports[i].is_input == target.is_input) ++ordinal;
    }
    return ordinal;
}

uint32_t NodeDescriptor::audio_input_count() const {
    uint32_t n = 0;
    for (const auto& p : ports) n += (p.kind == PortKind::Audio && p.is_input) ? 1u : 0u;
    return n;
}

uint32_t NodeDescriptor::audio_output_count() const {
    uint32_t n = 0;
    for (const auto& p : ports) n += (p.kind == PortKind::Audio && !p.is_input) ? 1u : 0u;
    return n;
}

Json NodeDescriptor::to_json() const {
    Json j = Json::object();
    j.set("type", type);
    j.set("node_version", node_version);
    j.set("label", label);
    j.set("category", category);
    if (!description.empty()) j.set("description", description);
    j.set("backend", backend);
    Json ps = Json::array();
    for (const auto& p : ports) ps.push_back(p.to_json());
    j.set("ports", std::move(ps));
    Json params = Json::array();
    for (const auto& p : parameters) params.push_back(p.to_json());
    j.set("parameters", std::move(params));
    return j;
}

bool NodeRegistry::add(NodeDescriptor descriptor) {
    auto key = std::make_pair(descriptor.type, descriptor.node_version);
    if (nodes_.count(key) != 0) return false;
    nodes_.emplace(std::move(key), std::move(descriptor));
    return true;
}

const NodeDescriptor* NodeRegistry::find(const std::string& type, int node_version) const {
    auto it = nodes_.find(std::make_pair(type, node_version));
    return it == nodes_.end() ? nullptr : &it->second;
}

bool NodeRegistry::has_type(const std::string& type) const {
    return !versions_of(type).empty();
}

std::vector<int> NodeRegistry::versions_of(const std::string& type) const {
    std::vector<int> out;
    for (const auto& [key, d] : nodes_) {
        if (key.first == type) out.push_back(key.second);
    }
    return out;
}

std::vector<const NodeDescriptor*> NodeRegistry::all() const {
    std::vector<const NodeDescriptor*> out;
    out.reserve(nodes_.size());
    for (const auto& [key, d] : nodes_) out.push_back(&d);
    return out;
}

Json NodeRegistry::to_json() const {
    Json arr = Json::array();
    for (const auto* d : all()) arr.push_back(d->to_json());
    return arr;
}

const NodeRegistry& default_registry() {
    static const NodeRegistry registry = [] {
        NodeRegistry r;
        register_builtin_nodes(r);
        return r;
    }();
    return registry;
}

}  // namespace sonoforge
