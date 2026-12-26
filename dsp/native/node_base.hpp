#pragma once
// Shared helpers for native C++ DSP nodes.
//
// SegmentedNode splits each block at event offsets so that parameter changes
// and triggers are sample accurate. Because no state depends on block
// boundaries, rendering with 64/128/256-frame blocks gives identical output.

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <vector>

#include "sonoforge/dsp_node.hpp"

namespace sonoforge::dsp {

inline constexpr double kPi = 3.14159265358979323846;
inline constexpr double kTwoPi = 2.0 * kPi;

inline float db_to_gain(double db) noexcept {
    return static_cast<float>(std::pow(10.0, db / 20.0));
}

namespace detail {
// Set by SegmentedNode::prepare() on the preparing (non-real-time) thread, so
// that smoothers configured inside on_prepare() learn where their node
// publishes the ramp length of the parameter event being delivered. The audio
// thread only follows the stored pointer, never this variable.
inline thread_local const uint32_t* preparing_ramp_frames = nullptr;
}  // namespace detail

// Linear ramp towards a target over a fixed number of samples.
//
// Manual changes take the configured smoothing time. When the change belongs
// to a planned curve (ParameterEvent::ramp_frames, linear automation), the
// ramp takes exactly that many samples instead, so the value follows the curve
// sample by sample with no lag. This needs no code in the node as long as
// configure() is called from on_prepare() and set_target() from on_parameter().
class LinearSmoother {
public:
    void configure(double sample_rate, double smoothing_ms) noexcept {
        ramp_samples_ = std::max<uint32_t>(1, static_cast<uint32_t>(std::lround(sample_rate * smoothing_ms / 1000.0)));
        if (smoothing_ms <= 0.0) ramp_samples_ = 1;
        event_ramp_frames_ = detail::preparing_ramp_frames;
    }
    void reset(double value) noexcept {
        current_ = target_ = value;
        remaining_ = 0;
        step_ = 0.0;
    }
    void set_target(double value) noexcept {
        target_ = value;
        const uint32_t planned = event_ramp_frames_ != nullptr ? *event_ramp_frames_ : 0;
        if (planned == 0 && ramp_samples_ <= 1) {
            current_ = value;
            remaining_ = 0;
            return;
        }
        remaining_ = planned != 0 ? planned : ramp_samples_;
        step_ = (target_ - current_) / static_cast<double>(remaining_);
    }
    double next() noexcept {
        if (remaining_ > 0) {
            current_ += step_;
            if (--remaining_ == 0) current_ = target_;
        }
        return current_;
    }
    bool smoothing() const noexcept { return remaining_ > 0; }
    double current() const noexcept { return current_; }
    double target() const noexcept { return target_; }

private:
    double current_ = 0.0;
    double target_ = 0.0;
    double step_ = 0.0;
    uint32_t remaining_ = 0;
    uint32_t ramp_samples_ = 1;
    const uint32_t* event_ramp_frames_ = nullptr;  // owned by the node
};

class SegmentedNode : public IDspNode {
public:
    explicit SegmentedNode(size_t parameter_count) : initial_(parameter_count, 0.0), params_(parameter_count, 0.0) {}
    // Smoothers point into the node, so it must stay where it was created.
    SegmentedNode(const SegmentedNode&) = delete;
    SegmentedNode& operator=(const SegmentedNode&) = delete;

    void set_initial_parameter(uint32_t index, double value) override {
        if (index < initial_.size()) initial_[index] = params_[index] = value;
    }

    bool prepare(double sample_rate, uint32_t max_block_frames) override {
        sample_rate_ = sample_rate;
        max_block_frames_ = max_block_frames;
        const uint32_t* previous = detail::preparing_ramp_frames;
        detail::preparing_ramp_frames = &event_ramp_frames_;
        const bool ok = on_prepare();
        detail::preparing_ramp_frames = previous;
        return ok;
    }

    void reset() noexcept override {
        for (size_t i = 0; i < params_.size(); ++i) params_[i] = initial_[i];
        on_reset();
    }

    void process(const ProcessContext& ctx, const NodeIO& io) noexcept final {
        const auto& pe = ctx.parameter_events;
        const auto& te = ctx.trigger_events;
        const uint32_t frames = ctx.frame_count;
        size_t pi = 0, ti = 0;
        uint32_t pos = 0;
        while (pos < frames) {
            while (pi < pe.size() && pe[pi].frame_offset <= pos) {
                const auto& e = pe[pi++];
                if (e.parameter_index < params_.size()) {
                    params_[e.parameter_index] = e.value;
                    event_ramp_frames_ = e.ramp_frames;
                    on_parameter(e.parameter_index, e.value);
                    event_ramp_frames_ = 0;
                }
            }
            while (ti < te.size() && te[ti].frame_offset <= pos) {
                const auto& e = te[ti++];
                on_trigger(e.event_port_index, e.event_id);
            }
            uint32_t next = frames;
            if (pi < pe.size()) next = std::min(next, pe[pi].frame_offset);
            if (ti < te.size()) next = std::min(next, te[ti].frame_offset);
            if (next <= pos) next = pos + 1;  // defensive: never stall
            next = std::min(next, frames);
            render(io, pos, next - pos);
            pos = next;
        }
    }

protected:
    virtual bool on_prepare() { return true; }
    virtual void on_reset() noexcept = 0;
    virtual void on_parameter(uint32_t /*index*/, double /*value*/) noexcept {}
    virtual void on_trigger(uint32_t /*port*/, uint64_t /*event_id*/) noexcept {}
    // Renders frames [offset, offset + count) of the current block.
    virtual void render(const NodeIO& io, uint32_t offset, uint32_t count) noexcept = 0;

    double param(size_t index) const noexcept { return params_[index]; }
    double sample_rate() const noexcept { return sample_rate_; }
    uint32_t max_block_frames() const noexcept { return max_block_frames_; }

    static const float* input_channel(const NodeIO& io, size_t port, uint32_t channel) noexcept {
        if (port >= io.audio_inputs.size() || channel >= io.audio_inputs[port].channel_count) return nullptr;
        return io.audio_inputs[port].channels[channel];
    }
    static float* output_channel(const NodeIO& io, size_t port, uint32_t channel) noexcept {
        if (port >= io.audio_outputs.size() || channel >= io.audio_outputs[port].channel_count) return nullptr;
        return io.audio_outputs[port].channels[channel];
    }

private:
    std::vector<double> initial_;
    std::vector<double> params_;
    double sample_rate_ = 48000.0;
    uint32_t max_block_frames_ = 256;
    uint32_t event_ramp_frames_ = 0;  // ramp length of the event being delivered
};

}  // namespace sonoforge::dsp
