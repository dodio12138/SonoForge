#include "sonoforge/renderer.hpp"

#include <algorithm>
#include <cmath>

namespace sonoforge {

Json RenderStats::to_json() const {
    Json j = Json::object();
    j.set("frames", frames);
    j.set("peak", static_cast<double>(peak));
    j.set("peak_dbfs", peak > 0.0f ? 20.0 * std::log10(static_cast<double>(peak)) : -1000.0);
    j.set("rms", rms);
    j.set("non_finite_samples", non_finite);
    j.set("clipped_samples", clipped);
    j.set("dropped_events", dropped_events);
    j.set("hit_max_length", hit_max_length);
    return j;
}

RenderedAudio render_offline(ExecutionPlan& plan, const ResolvedGraph& graph, const RenderOptions& options) {
    RenderedAudio audio;
    audio.sample_rate = plan.sample_rate();
    const uint32_t channels = plan.output_channels();
    const uint32_t block = std::min(options.block_frames == 0 ? graph.audio.max_block_frames : options.block_frames,
                                    plan.max_block_frames());

    bool fixed = graph.render.fixed;
    uint64_t total = graph.render.duration_frames;
    if (options.duration_frames) {
        fixed = true;
        total = *options.duration_frames;
    }
    const uint64_t max_frames = fixed ? total : std::max<uint64_t>(graph.render.max_frames, 1);
    const uint64_t min_frames = plan.last_scheduled_frame() + 1;
    const float threshold = graph.render.tail_threshold;
    const uint64_t hold = std::max<uint64_t>(graph.render.tail_hold_frames, 1);

    audio.channels.assign(channels, {});
    for (auto& ch : audio.channels) ch.reserve(static_cast<size_t>(std::min<uint64_t>(max_frames, 48000ull * 60)));

    std::vector<std::vector<float>> scratch(channels, std::vector<float>(block, 0.0f));
    std::vector<float*> ptrs;
    for (auto& s : scratch) ptrs.push_back(s.data());

    plan.reset();
    uint64_t rendered = 0;
    uint64_t silent_run = 0;
    uint64_t silence_start = 0;
    bool done = false;
    while (!done && rendered < max_frames) {
        const uint32_t n = static_cast<uint32_t>(std::min<uint64_t>(block, max_frames - rendered));
        plan.process_block(n, ptrs.data());
        for (uint32_t c = 0; c < channels; ++c) {
            audio.channels[c].insert(audio.channels[c].end(), scratch[c].begin(), scratch[c].begin() + n);
        }
        if (!fixed) {
            // Per-sample tail detection so the cut point is block-size independent.
            for (uint32_t i = 0; i < n; ++i) {
                const uint64_t frame = rendered + i;
                float m = 0.0f;
                for (uint32_t c = 0; c < channels; ++c) m = std::max(m, std::fabs(scratch[c][i]));
                if (frame < min_frames || !(m < threshold)) {
                    silent_run = 0;
                    continue;
                }
                if (silent_run == 0) silence_start = frame;
                if (++silent_run >= hold) {
                    done = true;
                    break;
                }
            }
        }
        rendered += n;
    }
    uint64_t final_frames = rendered;
    if (!fixed) {
        if (done) final_frames = std::max<uint64_t>(silence_start, min_frames);
        else audio.stats.hit_max_length = true;
    }
    for (auto& ch : audio.channels) ch.resize(static_cast<size_t>(final_frames));

    // Statistics; non-finite samples are counted and zeroed (never masked silently).
    RenderStats& st = audio.stats;
    st.frames = final_frames;
    double sum_sq = 0.0;
    for (auto& ch : audio.channels) {
        for (float& x : ch) {
            if (!std::isfinite(x)) {
                ++st.non_finite;
                x = 0.0f;
                continue;
            }
            const float a = std::fabs(x);
            st.peak = std::max(st.peak, a);
            if (a > 1.0f) ++st.clipped;
            sum_sq += static_cast<double>(x) * x;
        }
    }
    const double count = static_cast<double>(final_frames) * channels;
    st.rms = count > 0 ? std::sqrt(sum_sq / count) : 0.0;
    st.dropped_events = plan.dropped_event_count();
    return audio;
}

std::optional<RenderedAudio> render_project(const Project& project, const NodeRegistry& registry,
                                            const RenderOptions& options, Diagnostics& diags,
                                            const ValidationOptions& validation) {
    auto result = validate_project(project, registry, validation);
    diags.append(result.diagnostics);
    if (!result.ok()) return std::nullopt;
    const uint32_t block = options.block_frames == 0 ? project.audio.max_block_frames : options.block_frames;
    auto plan = ExecutionPlan::build(*result.graph, block, diags);
    if (!plan) return std::nullopt;
    RenderOptions opts = options;
    opts.block_frames = block;
    auto audio = render_offline(*plan, *result.graph, opts);
    report_render_stats(audio.stats, diags);
    return audio;
}

void report_render_stats(const RenderStats& stats, Diagnostics& diags) {
    if (stats.non_finite > 0) {
        diags.error("E_RENDER_NON_FINITE",
                    std::to_string(stats.non_finite) + " NaN/Inf samples were produced (replaced by 0 in the output)");
    }
    if (stats.clipped > 0) {
        diags.warning("W_RENDER_CLIPPED", std::to_string(stats.clipped) + " samples exceed full scale (|x| > 1)");
    }
    if (stats.dropped_events > 0) {
        diags.warning("W_RENDER_DROPPED_EVENTS", std::to_string(stats.dropped_events) + " events exceeded queue capacity");
    }
    if (stats.hit_max_length) {
        diags.warning("W_RENDER_MAX_LENGTH", "tail detection reached max_frames before the sound decayed");
    }
    if (stats.frames > 0 && stats.peak == 0.0f) {
        diags.warning("W_RENDER_SILENT", "render produced complete silence");
    }
}

}  // namespace sonoforge
