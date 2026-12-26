#pragma once
// Machine-readable diagnostics: {code, message, node_id?, field_path?, severity}.
// The editor uses `field_path` to highlight the offending field.

#include <string>
#include <vector>

#include "sonoforge/json.hpp"

namespace sonoforge {

enum class Severity { Info, Warning, Error };

const char* severity_name(Severity s) noexcept;

struct Diagnostic {
    std::string code;        // Stable identifier, e.g. "E_PORT_KIND_MISMATCH".
    std::string message;     // Human readable explanation.
    std::string node_id;     // Optional: offending node.
    std::string field_path;  // Optional: JSON path, e.g. "connections[1].to.port".
    Severity severity = Severity::Error;

    Json to_json() const;
    std::string to_string() const;
};

class Diagnostics {
public:
    void error(std::string code, std::string message, std::string field_path = {}, std::string node_id = {});
    void warning(std::string code, std::string message, std::string field_path = {}, std::string node_id = {});
    void info(std::string code, std::string message, std::string field_path = {}, std::string node_id = {});
    void add(Diagnostic d) { items_.push_back(std::move(d)); }
    void append(const Diagnostics& other);

    bool has_errors() const noexcept;
    size_t error_count() const noexcept;
    size_t warning_count() const noexcept;
    bool has_code(const std::string& code) const noexcept;
    const Diagnostic* find_code(const std::string& code) const noexcept;

    const std::vector<Diagnostic>& items() const noexcept { return items_; }
    bool empty() const noexcept { return items_.empty(); }

    Json to_json() const;

private:
    std::vector<Diagnostic> items_;
};

}  // namespace sonoforge
