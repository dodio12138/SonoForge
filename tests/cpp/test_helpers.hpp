#pragma once
// Shared helpers for SonoForge tests.

#include <algorithm>
#include <cmath>
#include <filesystem>
#include <string>
#include <vector>

#include "sonoforge/sonoforge.hpp"
#include "test_framework.hpp"

#ifndef SONOFORGE_SOURCE_DIR
#define SONOFORGE_SOURCE_DIR "."
#endif

namespace sf_test {

inline std::string source_path(const std::string& rel) {
    return std::string(SONOFORGE_SOURCE_DIR) + "/" + rel;
}

// All *.json projects in presets/ and examples/ (relative paths, sorted).
inline std::vector<std::string> all_project_files(bool presets_only = false) {
    std::vector<std::string> out;
    for (const char* dir : {"presets", "examples"}) {
        if (presets_only && std::string(dir) != "presets") continue;
        for (const auto& e : std::filesystem::directory_iterator(source_path(dir))) {
            if (e.path().extension() == ".json") out.push_back(std::string(dir) + "/" + e.path().filename().string());
        }
    }
    std::sort(out.begin(), out.end());
    return out;
}

inline sonoforge::Project project_from_text(const std::string& text) {
    sonoforge::JsonParseError err;
    auto doc = sonoforge::parse_json(text, &err);
    if (!doc) {
        report(__FILE__, __LINE__, "test JSON does not parse: " + err.message + " line " + std::to_string(err.line));
        throw RequireFailure{};
    }
    sonoforge::Diagnostics diags;
    auto p = sonoforge::project_from_json(*doc, diags);
    if (!p || diags.has_errors()) {
        for (const auto& d : diags.items()) report(__FILE__, __LINE__, d.to_string());
        throw RequireFailure{};
    }
    return *p;
}

inline sonoforge::Project load_preset(const std::string& rel) {
    sonoforge::Diagnostics diags;
    auto p = sonoforge::load_project_file(source_path(rel), diags);
    if (!p || diags.has_errors()) {
        for (const auto& d : diags.items()) report(__FILE__, __LINE__, d.to_string());
        throw RequireFailure{};
    }
    return *p;
}

inline sonoforge::ValidationResult validate(const sonoforge::Project& p) {
    return sonoforge::validate_project(p, sonoforge::default_registry());
}

// Renders and requires success.
inline sonoforge::RenderedAudio render(const sonoforge::Project& p, uint32_t block = 0,
                                       std::optional<uint64_t> duration = std::nullopt) {
    sonoforge::Diagnostics diags;
    sonoforge::RenderOptions opts;
    opts.block_frames = block;
    opts.duration_frames = duration;
    auto audio = sonoforge::render_project(p, sonoforge::default_registry(), opts, diags);
    if (!audio) {
        for (const auto& d : diags.items()) report(__FILE__, __LINE__, d.to_string());
        throw RequireFailure{};
    }
    return *audio;
}

inline double max_abs_diff(const sonoforge::RenderedAudio& a, const sonoforge::RenderedAudio& b) {
    if (a.channels.size() != b.channels.size()) return 1e9;
    double m = 0.0;
    for (size_t c = 0; c < a.channels.size(); ++c) {
        if (a.channels[c].size() != b.channels[c].size()) return 1e9;
        for (size_t i = 0; i < a.channels[c].size(); ++i) {
            m = std::max(m, std::fabs(static_cast<double>(a.channels[c][i]) - b.channels[c][i]));
        }
    }
    return m;
}

inline double rms(const std::vector<float>& x, size_t begin, size_t end) {
    end = std::min(end, x.size());
    if (end <= begin) return 0.0;
    double s = 0.0;
    for (size_t i = begin; i < end; ++i) s += static_cast<double>(x[i]) * x[i];
    return std::sqrt(s / static_cast<double>(end - begin));
}

}  // namespace sf_test
