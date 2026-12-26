#pragma once
// Offline rendering: Project/ResolvedGraph -> planar float buffers -> WAV.

#include <cstdint>
#include <optional>
#include <string>
#include <vector>

#include "sonoforge/diagnostics.hpp"
#include "sonoforge/execution_plan.hpp"
#include "sonoforge/validator.hpp"

namespace sonoforge {

struct RenderOptions {
    uint32_t block_frames = 0;                    // 0 = project audio.max_block_frames
    std::optional<uint64_t> duration_frames;      // overrides the project's render settings
};

struct RenderStats {
    uint64_t frames = 0;
    float peak = 0.0f;           // max |x| over finite samples
    double rms = 0.0;
    uint64_t non_finite = 0;     // NaN / Inf samples (replaced by 0 in the output)
    uint64_t clipped = 0;        // |x| > 1
    uint64_t dropped_events = 0;
    bool hit_max_length = false; // tail mode stopped at max_frames

    Json to_json() const;
};

struct RenderedAudio {
    double sample_rate = 48000.0;
    std::vector<std::vector<float>> channels;  // planar
    RenderStats stats;

    uint64_t frame_count() const noexcept { return channels.empty() ? 0 : channels.front().size(); }
};

// Renders a validated graph. The plan is reset before rendering.
RenderedAudio render_offline(ExecutionPlan& plan, const ResolvedGraph& graph, const RenderOptions& options = {});

// Convenience: validate + build + render. Returns std::nullopt on errors.
std::optional<RenderedAudio> render_project(const Project& project, const NodeRegistry& registry,
                                            const RenderOptions& options, Diagnostics& diags,
                                            const ValidationOptions& validation = {});

// Reports W_/E_ diagnostics derived from render statistics (NaN, clipping, ...).
void report_render_stats(const RenderStats& stats, Diagnostics& diags);

}  // namespace sonoforge
