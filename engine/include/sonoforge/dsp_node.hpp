#pragma once
// DSP node contract v0.1 (see docs/dsp-node-contract.md).
//
// Threading rules:
//   * Construction, set_initial_parameter() and prepare() run on a non-real-time
//     thread and may allocate.
//   * reset() and process() are real-time safe: no allocation, no locks,
//     no exceptions, no logging, no file I/O, no Python/LLM calls.

#include <cstdint>
#include <span>

namespace sonoforge {

enum class PortKind : uint8_t { Audio, Control, Event };
enum class UpdateRate : uint8_t { Static, Block, Sample };
enum class ParameterType : uint8_t { Float, Int, Bool, Enum, Seed };

struct AudioBlockView {
    // Non-interleaved (planar) data: channels[c][frame].
    float* const* channels = nullptr;
    uint32_t channel_count = 0;
    uint32_t frame_count = 0;
};

struct ConstAudioBlockView {
    const float* const* channels = nullptr;
    uint32_t channel_count = 0;
    uint32_t frame_count = 0;
};

struct ParameterEvent {
    uint32_t parameter_index;  // Index into the node descriptor's parameter list.
    uint32_t frame_offset;     // [0, frame_count)
    float value;               // Value in the parameter's storage domain.
    // 0: a plain change; the node smooths it its own way (de-clicking).
    // N > 0: a segment of a planned curve: the parameter moves in a straight
    // line and reaches `value` on the N-th frame counted from frame_offset
    // (frame_offset + N - 1). Only sent for parameters with smoothing.
    uint32_t ramp_frames = 0;
};

struct TriggerEvent {
    uint32_t event_port_index;  // Index among the node's *event input* ports.
    uint32_t frame_offset;      // [0, frame_count)
    uint64_t event_id;          // Used to derive per-event random streams.
};

struct ProcessContext {
    double sample_rate = 48000.0;
    uint32_t frame_count = 0;
    uint64_t absolute_frame = 0;
    // Both spans are sorted by frame_offset (stable). At equal offsets parameter
    // events are applied before trigger events.
    std::span<const ParameterEvent> parameter_events;
    std::span<const TriggerEvent> trigger_events;
};

struct NodeIO {
    // One view per audio input / output port, in descriptor order.
    std::span<const ConstAudioBlockView> audio_inputs;
    std::span<const AudioBlockView> audio_outputs;
    // Control / event ports are dispatched by the execution plan (events are
    // delivered through ProcessContext::trigger_events in V0.1).
};

// Information available to a node factory at graph-compile time.
struct NodeCreateContext {
    uint64_t node_seed = 0;          // hash(project_seed, node_id)
    uint32_t project_channels = 2;   // audio.output_channels of the project
};

class IDspNode {
public:
    virtual ~IDspNode() = default;

    // Non-real-time. Called for every parameter before prepare(), with values
    // already validated/clamped to the descriptor range. Static parameters
    // (e.g. mode_count) are only ever delivered through this function.
    virtual void set_initial_parameter(uint32_t index, double value) = 0;

    // Non-real-time; may allocate memory and create DSP state.
    virtual bool prepare(double sample_rate, uint32_t max_block_frames) = 0;

    // Resets internal state only (back to the initial parameter values).
    virtual void reset() noexcept = 0;

    // Real-time safe.
    virtual void process(const ProcessContext& ctx, const NodeIO& io) noexcept = 0;
};

}  // namespace sonoforge
