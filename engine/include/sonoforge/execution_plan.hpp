#pragma once
// ExecutionPlan: an immutable-topology, pre-allocated rendering plan compiled
// from a ResolvedGraph on a non-real-time thread.
//
// process_block() is real-time safe: all buffers and event queues are
// allocated in build(); events beyond the bounded per-node queue capacity are
// dropped and counted (dropped_event_count()).

#include <cstdint>
#include <memory>
#include <vector>

#include "sonoforge/diagnostics.hpp"
#include "sonoforge/dsp_node.hpp"
#include "sonoforge/validator.hpp"

namespace sonoforge {

// Automation is sampled on a fixed absolute-frame grid (plus exact point
// frames), so the generated parameter events do not depend on block size.
// Parameters with smoothing get straight segments between those frames
// (ParameterEvent::ramp_frames) and follow linear automation exactly; other
// parameters are stepped on the grid.
inline constexpr uint32_t kAutomationGridFrames = 32;
inline constexpr uint32_t kMaxEventsPerNodePerBlock = 1024;
inline constexpr uint32_t kMaxLiveEventsPerNode = 256;

class ExecutionPlan {
public:
    ~ExecutionPlan();
    ExecutionPlan(const ExecutionPlan&) = delete;
    ExecutionPlan& operator=(const ExecutionPlan&) = delete;

    // Builds node instances, buffers and event queues. Returns nullptr and
    // reports E_PLAN_* diagnostics on failure.
    static std::unique_ptr<ExecutionPlan> build(const ResolvedGraph& graph, uint32_t max_block_frames,
                                                Diagnostics& diags);

    // Resets every node and the event/automation cursors to frame 0.
    // take 0 is the performance that was compiled. Any other take is a
    // different one of the same project: macro variation, event jitter and the
    // event ids (hence all per-event randomness inside nodes) are drawn again
    // from (project seed, take). Noise a node derives from its own seed only
    // (steady textures) stays the same; change the project seed for that.
    // Real-time safe.
    void reset(uint64_t take = 0) noexcept;

    // Live (real-time) events, applied at offset 0 of the next process_block().
    // `node` is the ResolvedGraph node index. Real-time safe; returns false
    // (and counts a dropped event) when the per-node live queue is full.
    bool add_live_parameter(size_t node, uint32_t parameter_index, float value) noexcept;
    // A trigger also draws every macro with variation again, from
    // (project seed, macro id, event_id); triggers sharing an event_id share the
    // draw. Different event ids inside one block are placed one frame apart so
    // each hit sees its own values. Parameters set with add_live_parameter()
    // are left alone from then on (until reset).
    bool add_live_trigger(size_t node, uint32_t event_port_ordinal, uint64_t event_id) noexcept;

    // When enabled, a node that outputs NaN / Inf is silenced for that block
    // and reset (its parameters are kept). Off by default: offline renders
    // report such samples instead.
    void set_non_finite_guard(bool enabled) noexcept { non_finite_guard_ = enabled; }
    uint64_t non_finite_reset_count() const noexcept { return non_finite_resets_; }
    // ResolvedGraph index of the node reset last (valid when the count is > 0).
    size_t last_non_finite_node() const noexcept { return last_non_finite_node_; }

    // Renders `frames` (<= max_block_frames) frames into planar `out`
    // (output_channels() pointers). Blocks must be contiguous: the plan tracks
    // the absolute frame position itself.
    void process_block(uint32_t frames, float* const* out) noexcept;

    uint32_t output_channels() const noexcept { return output_channels_; }
    uint32_t max_block_frames() const noexcept { return max_block_frames_; }
    double sample_rate() const noexcept { return sample_rate_; }
    uint64_t position() const noexcept { return position_; }
    uint64_t dropped_event_count() const noexcept { return dropped_events_; }
    // Frame of the last scheduled event or automation point (0 if none).
    uint64_t last_scheduled_frame() const noexcept { return last_scheduled_frame_; }

private:
    ExecutionPlan() = default;
    struct NodeSlot;
    struct InputSum;
    struct AutomationCursor;
    struct Variation;

    void draw_variations(uint64_t stream_tag, uint32_t ramp_frames) noexcept;
    void run_automation(AutomationCursor& a, uint64_t block_start, uint64_t block_end) noexcept;
    void run_ramped_automation(AutomationCursor& a, uint64_t block_start, uint64_t block_end) noexcept;
    void recover_non_finite(NodeSlot& slot, uint32_t frames) noexcept;

    std::vector<std::unique_ptr<NodeSlot>> slots_;  // in topological order
    std::vector<size_t> slot_of_node_;              // ResolvedGraph node index -> slot
    std::vector<InputSum> input_sums_;
    std::vector<AutomationCursor> automation_;
    std::vector<ResolvedEvent> events_;
    std::vector<uint64_t> compiled_event_ids_;       // event ids of take 0, indexed by ResolvedEvent::order
    std::vector<Variation> variations_;
    uint32_t variation_ramp_frames_ = 1;
    uint32_t live_offset_ = 0;                       // frame offset of live events being queued
    bool live_trigger_at_offset_ = false;
    uint64_t live_event_id_ = 0;
    std::vector<float> zero_buffer_;
    std::vector<const float*> zero_channels_;
    std::vector<std::vector<float>> master_;
    std::vector<float*> master_channels_;
    size_t next_event_ = 0;
    uint64_t position_ = 0;
    uint64_t dropped_events_ = 0;
    uint64_t last_scheduled_frame_ = 0;
    uint64_t last_automation_frame_ = 0;
    uint64_t non_finite_resets_ = 0;
    size_t last_non_finite_node_ = 0;
    bool non_finite_guard_ = false;
    uint32_t output_channels_ = 2;
    uint32_t max_block_frames_ = 256;
    double sample_rate_ = 48000.0;
    size_t output_slot_ = 0;
};

}  // namespace sonoforge
