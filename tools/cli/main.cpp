// sonoforge — command line front-end for the SonoForge engine.
//
//   sonoforge nodes    [--json]
//   sonoforge validate <project.json> [--json] [--asset-root DIR]
//   sonoforge render   <project.json> -o out.wav [options]
//   sonoforge variants <project.json> --count N --out-dir DIR [options]
//   sonoforge format   <project.json> [-o out.json]
//
// Exit codes: 0 = ok, 1 = validation/render errors, 2 = usage error.

#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <iostream>
#include <string>
#include <vector>

#include "sonoforge/sonoforge.hpp"

namespace fs = std::filesystem;
using namespace sonoforge;

namespace {

constexpr int kExitOk = 0;
constexpr int kExitError = 1;
constexpr int kExitUsage = 2;

void print_usage() {
    std::cout <<
        R"(SonoForge )" << engine_version_string() << R"( — parametric procedural sound engine

Usage:
  sonoforge nodes    [--json]                     List registered node types
  sonoforge validate <project> [--json]           Validate a Sound Graph project
  sonoforge render   <project> -o <out.wav>       Render offline to WAV
  sonoforge variants <project> --count N --out-dir <dir>
                                                  Render N seed variants
  sonoforge format   <project> [-o <out.json>]    Load and re-save (normalised)

Render / variant options:
  --block N            Processing block size in frames (default: project max_block_frames)
  --seed N             Override the project seed
  --macro id=value     Override a macro value (repeatable)
  --bit-depth 16|24|32f  Output sample format (default 24)
  --duration-frames N  Render exactly N frames (overrides tail detection)
  --stats-json         Print render statistics as JSON
  --asset-root DIR     Asset root directory (default: the project file's directory)
  --json               Print diagnostics as JSON
)";
}

struct Args {
    std::string command;
    std::string input;
    std::string output;
    std::string out_dir;
    std::string asset_root;
    std::vector<std::string> macros;
    std::optional<uint64_t> seed;
    std::optional<uint64_t> duration_frames;
    uint32_t block = 0;
    uint32_t count = 0;
    std::string bit_depth = "24";
    bool json = false;
    bool stats_json = false;
};

bool parse_u64(const std::string& s, uint64_t& out) {
    if (s.empty()) return false;
    char* end = nullptr;
    unsigned long long v = std::strtoull(s.c_str(), &end, 10);
    if (*end != '\0' || s[0] == '-') return false;
    out = v;
    return true;
}

std::optional<Args> parse_args(int argc, char** argv) {
    if (argc < 2) return std::nullopt;
    Args a;
    a.command = argv[1];
    for (int i = 2; i < argc; ++i) {
        std::string arg = argv[i];
        auto value = [&](const char* name) -> std::optional<std::string> {
            if (i + 1 >= argc) {
                std::cerr << "error: " << name << " requires a value\n";
                return std::nullopt;
            }
            return std::string(argv[++i]);
        };
        if (arg == "-o" || arg == "--output") {
            auto v = value("-o");
            if (!v) return std::nullopt;
            a.output = *v;
        } else if (arg == "--out-dir") {
            auto v = value("--out-dir");
            if (!v) return std::nullopt;
            a.out_dir = *v;
        } else if (arg == "--asset-root") {
            auto v = value("--asset-root");
            if (!v) return std::nullopt;
            a.asset_root = *v;
        } else if (arg == "--macro") {
            auto v = value("--macro");
            if (!v) return std::nullopt;
            a.macros.push_back(*v);
        } else if (arg == "--seed" || arg == "--block" || arg == "--count" || arg == "--duration-frames") {
            auto v = value(arg.c_str());
            uint64_t n = 0;
            if (!v || !parse_u64(*v, n)) {
                std::cerr << "error: " << arg << " expects a non-negative integer\n";
                return std::nullopt;
            }
            if (arg == "--seed") a.seed = n;
            else if (arg == "--block") a.block = static_cast<uint32_t>(n);
            else if (arg == "--count") a.count = static_cast<uint32_t>(n);
            else a.duration_frames = n;
        } else if (arg == "--bit-depth") {
            auto v = value("--bit-depth");
            if (!v) return std::nullopt;
            a.bit_depth = *v;
        } else if (arg == "--json") {
            a.json = true;
        } else if (arg == "--stats-json") {
            a.stats_json = true;
        } else if (arg == "-h" || arg == "--help") {
            return std::nullopt;
        } else if (!arg.empty() && arg[0] == '-') {
            std::cerr << "error: unknown option " << arg << "\n";
            return std::nullopt;
        } else if (a.input.empty()) {
            a.input = arg;
        } else {
            std::cerr << "error: unexpected argument " << arg << "\n";
            return std::nullopt;
        }
    }
    return a;
}

void print_diagnostics(const Diagnostics& diags, bool json) {
    if (json) {
        std::cout << diags.to_json().dump(2) << "\n";
        return;
    }
    for (const auto& d : diags.items()) std::cerr << d.to_string() << "\n";
}

std::optional<Project> load(const Args& a, Diagnostics& diags) {
    auto project = load_project_file(a.input, diags);
    if (!project) return std::nullopt;
    if (a.seed) project->seed = *a.seed;
    for (const auto& m : a.macros) {
        auto eq = m.find('=');
        if (eq == std::string::npos) {
            diags.error("E_CLI_MACRO", "--macro expects id=value, got '" + m + "'");
            continue;
        }
        std::string err;
        if (!set_macro_from_string(*project, m.substr(0, eq), m.substr(eq + 1), &err)) diags.error("E_CLI_MACRO", err);
    }
    return project;
}

// {node_id: {parameter: value}} after defaults, bindings and automation@0;
// enums as option strings, bools as booleans.
Json resolved_parameters_json(const ResolvedGraph& graph) {
    Json out = Json::object();
    for (const auto& node : graph.nodes) {
        Json params = Json::object();
        for (size_t i = 0; i < node.parameters.size(); ++i) {
            const auto& pd = node.descriptor->parameters[i];
            const double v = node.parameters[i];
            switch (pd.type) {
                case ParameterType::Enum: {
                    const auto idx = static_cast<size_t>(v);
                    params.set(pd.id, idx < pd.enum_values.size() ? Json(pd.enum_values[idx]) : Json(nullptr));
                    break;
                }
                case ParameterType::Bool: params.set(pd.id, v != 0.0); break;
                case ParameterType::Int:
                case ParameterType::Seed: params.set(pd.id, static_cast<int64_t>(v)); break;
                case ParameterType::Float: params.set(pd.id, v); break;
            }
        }
        out.set(node.id, std::move(params));
    }
    return out;
}

ValidationOptions validation_options(const Args& a) {
    ValidationOptions o;
    o.asset_root = a.asset_root.empty() ? fs::absolute(a.input).parent_path() : fs::path(a.asset_root);
    return o;
}

int cmd_nodes(const Args& a) {
    const auto& reg = default_registry();
    if (a.json) {
        std::cout << reg.to_json().dump(2) << "\n";
        return kExitOk;
    }
    for (const auto* d : reg.all()) {
        std::cout << d->type << " v" << d->node_version << "  [" << d->category << ", " << d->backend << "]  "
                  << d->label << "\n";
        for (const auto& p : d->ports) {
            std::cout << "    port  " << p.id << " (" << to_string(p.kind) << " " << (p.is_input ? "in" : "out");
            if (p.kind == PortKind::Audio) {
                std::cout << ", " << (p.channel_count == kProjectChannels ? std::string("project")
                                                                          : std::to_string(p.channel_count))
                          << "ch";
            }
            if (p.multi_input) std::cout << ", multi";
            std::cout << ")\n";
        }
        for (const auto& p : d->parameters) {
            std::cout << "    param " << p.id << " : " << to_string(p.type);
            if (!p.unit.empty()) std::cout << " [" << p.unit << "]";
            if (p.type == ParameterType::Enum) {
                std::cout << " {";
                for (size_t i = 0; i < p.enum_values.size(); ++i) std::cout << (i ? "," : "") << p.enum_values[i];
                std::cout << "}";
            } else {
                std::cout << " " << p.min_value << ".." << p.max_value << " (default " << p.default_value << ")";
            }
            std::cout << " " << to_string(p.update_rate) << "\n";
        }
    }
    return kExitOk;
}

int cmd_validate(const Args& a) {
    Diagnostics diags;
    auto project = load(a, diags);
    if (project) {
        auto result = validate_project(*project, default_registry(), validation_options(a));
        diags.append(result.diagnostics);
    }
    print_diagnostics(diags, a.json);
    if (!a.json) {
        std::cerr << (diags.has_errors() ? "INVALID" : "OK") << ": " << diags.error_count() << " error(s), "
                  << diags.warning_count() << " warning(s)\n";
    }
    return diags.has_errors() ? kExitError : kExitOk;
}

bool render_to_file(const Project& project, const Args& a, const std::string& path, Diagnostics& diags,
                    RenderStats* stats_out) {
    WavSampleFormat fmt;
    if (!parse_wav_sample_format(a.bit_depth, fmt)) {
        diags.error("E_CLI_BIT_DEPTH", "--bit-depth must be 16, 24 or 32f");
        return false;
    }
    RenderOptions opts;
    opts.block_frames = a.block;
    opts.duration_frames = a.duration_frames;
    auto audio = render_project(project, default_registry(), opts, diags, validation_options(a));
    if (!audio) return false;
    std::string err;
    if (!write_wav(path, audio->channels, static_cast<uint32_t>(audio->sample_rate), fmt, &err)) {
        diags.error("E_IO", err);
        return false;
    }
    if (stats_out) *stats_out = audio->stats;
    return !diags.has_errors();
}

int cmd_render(const Args& a) {
    if (a.output.empty()) {
        std::cerr << "error: render requires -o <out.wav>\n";
        return kExitUsage;
    }
    Diagnostics diags;
    auto project = load(a, diags);
    RenderStats stats;
    bool ok = project && !diags.has_errors() && render_to_file(*project, a, a.output, diags, &stats);
    if (a.json) {
        // One machine-readable report: {ok, output, diagnostics, stats?, resolved_parameters?}.
        Json report = Json::object();
        report.set("ok", ok);
        report.set("output", a.output);
        report.set("diagnostics", diags.to_json());
        if (ok) {
            report.set("stats", stats.to_json());
            auto resolved = validate_project(*project, default_registry(), validation_options(a));
            if (resolved.graph) report.set("resolved_parameters", resolved_parameters_json(*resolved.graph));
        }
        std::cout << report.dump(2) << "\n";
        return ok ? kExitOk : kExitError;
    }
    print_diagnostics(diags, false);
    if (ok) {
        if (a.stats_json) {
            std::cout << stats.to_json().dump(2) << "\n";
        } else {
            std::cerr << "wrote " << a.output << ": " << stats.frames << " frames, peak "
                      << (stats.peak > 0 ? 20.0 * std::log10(stats.peak) : -1000.0) << " dBFS\n";
        }
    }
    return ok ? kExitOk : kExitError;
}

int cmd_variants(const Args& a) {
    if (a.out_dir.empty() || a.count == 0) {
        std::cerr << "error: variants requires --count N (> 0) and --out-dir DIR\n";
        return kExitUsage;
    }
    Diagnostics diags;
    auto project = load(a, diags);
    if (!project || diags.has_errors()) {
        print_diagnostics(diags, a.json);
        return kExitError;
    }
    std::error_code ec;
    fs::create_directories(a.out_dir, ec);
    if (ec) {
        std::cerr << "error: cannot create " << a.out_dir << ": " << ec.message() << "\n";
        return kExitError;
    }
    const uint64_t base_seed = project->seed;
    Json summary = Json::array();
    int failures = 0;
    for (uint32_t i = 0; i < a.count; ++i) {
        Project variant = *project;
        variant.seed = base_seed + i;
        char name[64];
        std::snprintf(name, sizeof(name), "%s_seed%llu.wav", project->name.c_str(),
                      static_cast<unsigned long long>(variant.seed));
        const std::string path = (fs::path(a.out_dir) / name).string();
        Diagnostics vd;
        RenderStats stats;
        bool ok = render_to_file(variant, a, path, vd, &stats);
        if (!ok) {
            ++failures;
            print_diagnostics(vd, false);
        }
        Json row = Json::object();
        row.set("seed", variant.seed);
        row.set("file", path);
        row.set("ok", ok);
        row.set("stats", stats.to_json());
        summary.push_back(std::move(row));
    }
    const std::string summary_path = (fs::path(a.out_dir) / "variants.json").string();
    if (FILE* f = std::fopen(summary_path.c_str(), "wb")) {
        const std::string s = summary.dump(2) + "\n";
        std::fwrite(s.data(), 1, s.size(), f);
        std::fclose(f);
    }
    std::cerr << "rendered " << (a.count - static_cast<uint32_t>(failures)) << "/" << a.count << " variants into "
              << a.out_dir << " (summary: " << summary_path << ")\n";
    return failures == 0 ? kExitOk : kExitError;
}

int cmd_format(const Args& a) {
    Diagnostics diags;
    auto project = load_project_file(a.input, diags);
    if (!project) {
        print_diagnostics(diags, a.json);
        return kExitError;
    }
    if (a.output.empty()) {
        std::cout << project_to_json(*project).dump(2) << "\n";
    } else if (!save_project_file(*project, a.output, diags)) {
        print_diagnostics(diags, a.json);
        return kExitError;
    }
    print_diagnostics(diags, false);
    return kExitOk;
}

}  // namespace

int main(int argc, char** argv) {
    auto args = parse_args(argc, argv);
    if (!args) {
        print_usage();
        return kExitUsage;
    }
    const auto& a = *args;
    if (a.command == "nodes") return cmd_nodes(a);
    if (a.command == "version" || a.command == "--version") {
        std::cout << engine_version_string() << "\n";
        return kExitOk;
    }
    if (a.input.empty()) {
        std::cerr << "error: missing <project> argument\n";
        print_usage();
        return kExitUsage;
    }
    if (a.command == "validate") return cmd_validate(a);
    if (a.command == "render") return cmd_render(a);
    if (a.command == "variants") return cmd_variants(a);
    if (a.command == "format") return cmd_format(a);
    std::cerr << "error: unknown command '" << a.command << "'\n";
    print_usage();
    return kExitUsage;
}
