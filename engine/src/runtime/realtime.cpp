#include "sonoforge/realtime.hpp"

#include <algorithm>
#include <cmath>
#include <cstring>

namespace sonoforge {

RealtimeEngine::RealtimeEngine(const NodeRegistry& registry, uint32_t max_block_frames)
    : registry_(registry), max_block_frames_(std::clamp<uint32_t>(max_block_frames, 1, 8192)) {
    scratch_.assign(static_cast<size_t>(kMaxChannels) * max_block_frames_, 0.0f);
    for (uint32_t ch = 0; ch < kMaxChannels; ++ch) channel_ptrs_[ch] = scratch_.data() + ch * max_block_frames_;
}

RealtimeEngine::~RealtimeEngine() {
    // The audio thread must have stopped calling process() by now.
    delete pending_.exchange(nullptr);
    delete current_;
    collect_garbage();
}

bool RealtimeEngine::load(const Project& project, Diagnostics& diags, const ValidationOptions& options) {
    collect_garbage();
    auto result = validate_project(project, registry_, options);
    diags.append(result.diagnostics);
    if (!result.ok()) return false;
    if (result.graph->audio.output_channels > kMaxChannels) {
        diags.error("E_REALTIME_CHANNELS", "real-time engine supports up to 8 output channels");
        return false;
    }
    auto plan = ExecutionPlan::build(*result.graph, max_block_frames_, diags);
    if (!plan) return false;
    plan->set_non_finite_guard(true);
    for (const auto& v : result.graph->variations) {
        for (const auto& target : v.static_targets) {
            diags.info("I_VARIATION_STATIC",
                       "macro '" + v.macro_id + "' varies '" + target +
                           "' once per load only: the parameter is static, so live triggers cannot change it",
                       "macros." + v.macro_id + ".variation");
        }
    }

    auto box = std::make_unique<PlanBox>();
    box->plan = std::move(plan);
    box->generation = generation_ + 1;

    // Publish. If the audio thread never picked up the previous pending plan,
    // we get it back here and can free it directly (it was never seen).
    PlanBox* unseen = pending_.exchange(box.release(), std::memory_order_acq_rel);
    delete unseen;

    generation_ += 1;
    output_channels_ = result.graph->audio.output_channels;
    sample_rate_ = result.graph->audio.sample_rate;
    graph_ = std::move(result.graph);
    return true;
}

bool RealtimeEngine::push_command(const Command& c) {
    if (commands_.push(c)) return true;
    commands_dropped_.fetch_add(1, std::memory_order_relaxed);
    return false;
}

bool RealtimeEngine::set_parameter(const std::string& node_id, const std::string& parameter_id, const Json& value,
                                   std::string* error) {
    auto fail = [&](const std::string& msg) {
        if (error) *error = msg;
        return false;
    };
    if (!graph_) return fail("no project loaded");
    for (size_t n = 0; n < graph_->nodes.size(); ++n) {
        const auto& node = graph_->nodes[n];
        if (node.id != node_id) continue;
        auto pi = node.descriptor->parameter_index(parameter_id);
        if (!pi) return fail("node '" + node_id + "' has no parameter '" + parameter_id + "'");
        const auto& pd = node.descriptor->parameters[*pi];
        if (pd.update_rate == UpdateRate::Static || pd.rebuild_required) {
            return fail("parameter '" + parameter_id + "' is static; change it in the project and load() again");
        }
        double v;
        if (pd.type == ParameterType::Enum) {
            if (!value.is_string()) return fail("enum parameter expects an option string");
            auto it = std::find(pd.enum_values.begin(), pd.enum_values.end(), value.as_string());
            if (it == pd.enum_values.end()) return fail("unknown option '" + value.as_string() + "'");
            v = static_cast<double>(it - pd.enum_values.begin());
        } else if (pd.type == ParameterType::Bool) {
            if (!value.is_bool()) return fail("bool parameter expects true/false");
            v = value.as_bool() ? 1.0 : 0.0;
        } else {
            if (!value.is_number()) return fail("parameter expects a number");
            v = std::clamp(value.as_double(), pd.min_value, pd.max_value);
            if (pd.type != ParameterType::Float) v = std::round(v);
        }
        Command c{CommandType::Parameter, generation_, static_cast<uint32_t>(n), static_cast<uint32_t>(*pi),
                  static_cast<float>(v), 0};
        return push_command(c) || fail("command queue full");
    }
    return fail("unknown node '" + node_id + "'");
}

bool RealtimeEngine::trigger(const std::string& node_id, const std::string& port_id, std::optional<uint64_t> event_id,
                             std::string* error) {
    auto fail = [&](const std::string& msg) {
        if (error) *error = msg;
        return false;
    };
    if (!graph_) return fail("no project loaded");
    for (size_t n = 0; n < graph_->nodes.size(); ++n) {
        const auto& node = graph_->nodes[n];
        if (node.id != node_id) continue;
        auto pi = node.descriptor->port_index(port_id);
        if (!pi) return fail("node '" + node_id + "' has no port '" + port_id + "'");
        const auto& port = node.descriptor->ports[*pi];
        if (port.kind != PortKind::Event || !port.is_input) return fail("'" + port_id + "' is not an event input");
        Command c{CommandType::Trigger, generation_, static_cast<uint32_t>(n), node.descriptor->port_ordinal(*pi), 0.0f,
                  event_id ? *event_id : next_event_id_++};
        return push_command(c) || fail("command queue full");
    }
    return fail("unknown node '" + node_id + "'");
}

bool RealtimeEngine::restart(uint64_t take) {
    if (!graph_) return false;
    return push_command(Command{CommandType::Restart, generation_, 0, 0, 0.0f, take});
}

size_t RealtimeEngine::collect_garbage() {
    size_t freed = 0;
    PlanBox* box = nullptr;
    while (retired_.pop(box)) {
        delete box;
        ++freed;
    }
    return freed;
}

void RealtimeEngine::process(float* const* out, uint32_t channels, uint32_t frames) noexcept {
    // 1. Swap in a newly published plan at the block boundary, but only when
    //    the retired queue can take the old one (never free on this thread).
    if (pending_.load(std::memory_order_acquire) != nullptr && retired_.size() < kRetireCapacity) {
        PlanBox* next = pending_.exchange(nullptr, std::memory_order_acq_rel);
        if (next != nullptr) {
            if (current_ != nullptr) retired_.push(current_);  // capacity checked above (single producer)
            current_ = next;
            plan_swaps_.fetch_add(1, std::memory_order_relaxed);
        }
    }

    // 2. Apply queued commands for the current generation. Generations in the
    //    queue never decrease, so a command for a plan that is published but
    //    not yet swapped in is parked (one slot) until the next block.
    const uint64_t current_generation = current_ ? current_->generation : 0;
    auto apply = [&](const Command& cmd) noexcept {
        if (current_ == nullptr || cmd.generation != current_generation) {
            commands_dropped_.fetch_add(1, std::memory_order_relaxed);
            return;
        }
        bool ok = true;
        switch (cmd.type) {
            case CommandType::Parameter: ok = current_->plan->add_live_parameter(cmd.node, cmd.index, cmd.value); break;
            case CommandType::Trigger: ok = current_->plan->add_live_trigger(cmd.node, cmd.index, cmd.event_id); break;
            case CommandType::Restart: current_->plan->reset(cmd.event_id); break;
        }
        (ok ? commands_applied_ : commands_dropped_).fetch_add(1, std::memory_order_relaxed);
    };
    bool parked = false;
    if (has_deferred_) {
        if (deferred_.generation > current_generation) {
            parked = true;  // still waiting for its plan
        } else {
            has_deferred_ = false;
            apply(deferred_);
        }
    }
    Command c{};
    while (!parked && commands_.pop(c)) {
        if (c.generation > current_generation) {
            deferred_ = c;
            has_deferred_ = true;
            parked = true;
            break;
        }
        apply(c);
    }

    // 3. Render plan-sized sub-blocks into the preallocated scratch buffers,
    //    then copy the channels the host asked for (extra ones are zeroed).
    const uint32_t plan_channels = current_ ? std::min<uint32_t>(current_->plan->output_channels(), kMaxChannels) : 0;
    uint32_t done = 0;
    while (done < frames) {
        const uint32_t n = std::min(frames - done, max_block_frames_);
        if (current_ != nullptr) {
            auto& plan = *current_->plan;
            const uint64_t before = plan.non_finite_reset_count();
            plan.process_block(n, channel_ptrs_.data());
            if (const uint64_t resets = plan.non_finite_reset_count() - before; resets > 0) {
                non_finite_resets_.fetch_add(resets, std::memory_order_relaxed);
                non_finite_where_.store(current_generation << 24 | (plan.last_non_finite_node() + 1),
                                        std::memory_order_relaxed);
            }
        }
        for (uint32_t ch = 0; ch < channels; ++ch) {
            if (out[ch] == nullptr) continue;
            if (ch < plan_channels) std::memcpy(out[ch] + done, channel_ptrs_[ch], sizeof(float) * n);
            else std::memset(out[ch] + done, 0, sizeof(float) * n);
        }
        done += n;
    }
    frames_processed_.fetch_add(frames, std::memory_order_relaxed);
}

RealtimeStats RealtimeEngine::stats() const noexcept {
    RealtimeStats s;
    s.frames_processed = frames_processed_.load(std::memory_order_relaxed);
    s.plan_swaps = plan_swaps_.load(std::memory_order_relaxed);
    s.commands_applied = commands_applied_.load(std::memory_order_relaxed);
    s.commands_dropped = commands_dropped_.load(std::memory_order_relaxed);
    s.non_finite_resets = non_finite_resets_.load(std::memory_order_relaxed);
    return s;
}

std::string RealtimeEngine::last_non_finite_node() const {
    const uint64_t where = non_finite_where_.load(std::memory_order_relaxed);
    if (where == 0 || !graph_ || (where >> 24) != generation_) return {};
    const size_t node = static_cast<size_t>(where & 0xffffff) - 1;
    return node < graph_->nodes.size() ? graph_->nodes[node].id : std::string();
}

}  // namespace sonoforge
