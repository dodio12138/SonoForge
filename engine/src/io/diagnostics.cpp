#include "sonoforge/diagnostics.hpp"

#include <algorithm>

namespace sonoforge {

const char* severity_name(Severity s) noexcept {
    switch (s) {
        case Severity::Info: return "info";
        case Severity::Warning: return "warning";
        case Severity::Error: return "error";
    }
    return "error";
}

Json Diagnostic::to_json() const {
    Json j = Json::object();
    j.set("code", code);
    j.set("message", message);
    if (!node_id.empty()) j.set("node_id", node_id);
    if (!field_path.empty()) j.set("field_path", field_path);
    j.set("severity", severity_name(severity));
    return j;
}

std::string Diagnostic::to_string() const {
    std::string s = std::string(severity_name(severity)) + " " + code;
    if (!field_path.empty()) s += " at " + field_path;
    if (!node_id.empty()) s += " [node " + node_id + "]";
    s += ": " + message;
    return s;
}

namespace {
Diagnostic make(Severity sev, std::string code, std::string message, std::string field_path, std::string node_id) {
    Diagnostic d;
    d.code = std::move(code);
    d.message = std::move(message);
    d.field_path = std::move(field_path);
    d.node_id = std::move(node_id);
    d.severity = sev;
    return d;
}
}  // namespace

void Diagnostics::error(std::string code, std::string message, std::string field_path, std::string node_id) {
    items_.push_back(make(Severity::Error, std::move(code), std::move(message), std::move(field_path), std::move(node_id)));
}

void Diagnostics::warning(std::string code, std::string message, std::string field_path, std::string node_id) {
    items_.push_back(make(Severity::Warning, std::move(code), std::move(message), std::move(field_path), std::move(node_id)));
}

void Diagnostics::info(std::string code, std::string message, std::string field_path, std::string node_id) {
    items_.push_back(make(Severity::Info, std::move(code), std::move(message), std::move(field_path), std::move(node_id)));
}

void Diagnostics::append(const Diagnostics& other) {
    items_.insert(items_.end(), other.items_.begin(), other.items_.end());
}

bool Diagnostics::has_errors() const noexcept {
    return error_count() > 0;
}

size_t Diagnostics::error_count() const noexcept {
    return static_cast<size_t>(std::count_if(items_.begin(), items_.end(),
                                             [](const Diagnostic& d) { return d.severity == Severity::Error; }));
}

size_t Diagnostics::warning_count() const noexcept {
    return static_cast<size_t>(std::count_if(items_.begin(), items_.end(),
                                             [](const Diagnostic& d) { return d.severity == Severity::Warning; }));
}

bool Diagnostics::has_code(const std::string& code) const noexcept {
    return find_code(code) != nullptr;
}

const Diagnostic* Diagnostics::find_code(const std::string& code) const noexcept {
    for (const auto& d : items_) {
        if (d.code == code) return &d;
    }
    return nullptr;
}

Json Diagnostics::to_json() const {
    Json arr = Json::array();
    for (const auto& d : items_) arr.push_back(d.to_json());
    return arr;
}

}  // namespace sonoforge
