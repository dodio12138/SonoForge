#pragma once
// NodeRegistry: (type, node_version) -> NodeDescriptor + factory.
// The registry is built at engine start-up; the audio thread never performs
// registration or lookups.

#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include "sonoforge/diagnostics.hpp"
#include "sonoforge/dsp_node.hpp"
#include "sonoforge/json.hpp"

namespace sonoforge {

const char* to_string(PortKind k) noexcept;
const char* to_string(UpdateRate r) noexcept;
const char* to_string(ParameterType t) noexcept;

struct ParameterDescriptor {
    std::string id;
    std::string label;
    std::string description;
    ParameterType type = ParameterType::Float;
    std::string unit;  // "Hz", "s", "ms", "dB", "ratio", "normalized", "count", ...
    double default_value = 0.0;
    double min_value = 0.0;
    double max_value = 1.0;
    double step = 0.0;                         // 0 = continuous
    std::string display_mapping = "linear";    // "linear" | "log" (UI only)
    UpdateRate update_rate = UpdateRate::Block;
    double smoothing_ms = 0.0;
    bool automatable = true;
    bool rebuild_required = false;
    std::vector<std::string> enum_values;      // ParameterType::Enum: value = index

    Json to_json() const;
};

// Channel count sentinel: the port uses the project's audio.output_channels.
inline constexpr uint32_t kProjectChannels = 0;

struct PortDescriptor {
    std::string id;
    PortKind kind = PortKind::Audio;
    uint32_t channel_count = 1;  // Audio only. kProjectChannels = follow project.
    bool is_input = true;
    bool multi_input = false;
    std::string description;

    Json to_json() const;
};

// Parameter values resolved by the validator, in descriptor order and in
// storage domain (enum -> index, bool -> 0/1).
using ResolvedParameterValues = std::vector<double>;

struct NodeValidationContext {
    double sample_rate = 48000.0;
    uint32_t project_channels = 2;
    std::string node_id;
    std::string field_path;  // e.g. "nodes[1]"
};

struct NodeDescriptor;
using NodeFactory = std::function<std::unique_ptr<IDspNode>(const NodeCreateContext&)>;
// Optional cross-parameter / runtime-constraint checks (e.g. Nyquist).
using NodeValidator = std::function<void(const NodeDescriptor&, const ResolvedParameterValues&,
                                         const NodeValidationContext&, Diagnostics&)>;

struct NodeDescriptor {
    std::string type;          // e.g. "sf.resonator.modal"
    int node_version = 1;
    std::string label;
    std::string category;      // "excitation", "resonator", "source", ...
    std::string description;
    std::string backend = "native";  // "native" | "faust"
    std::vector<PortDescriptor> ports;
    std::vector<ParameterDescriptor> parameters;
    NodeFactory factory;
    NodeValidator validate;    // may be empty

    // Lookup helpers (compile time only; never used on the audio thread).
    std::optional<size_t> parameter_index(const std::string& id) const;
    std::optional<size_t> port_index(const std::string& id) const;
    const PortDescriptor* find_port(const std::string& id) const;
    // Index of `port` among ports of the same kind and direction.
    uint32_t port_ordinal(size_t port_index) const;
    uint32_t audio_input_count() const;
    uint32_t audio_output_count() const;

    Json to_json() const;
};

class NodeRegistry {
public:
    // Returns false if (type, version) is already registered.
    bool add(NodeDescriptor descriptor);
    const NodeDescriptor* find(const std::string& type, int node_version) const;
    bool has_type(const std::string& type) const;
    std::vector<int> versions_of(const std::string& type) const;
    std::vector<const NodeDescriptor*> all() const;

    Json to_json() const;

private:
    std::map<std::pair<std::string, int>, NodeDescriptor> nodes_;
};

// Registers all built-in nodes (native C++ and, when enabled, Faust backed).
void register_builtin_nodes(NodeRegistry& registry);

// Convenience: a registry with all built-in nodes.
const NodeRegistry& default_registry();

}  // namespace sonoforge
