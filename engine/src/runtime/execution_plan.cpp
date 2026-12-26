#include "sonoforge/execution_plan.hpp"

#include <algorithm>
#include <bit>
#include <cmath>
#include <cstring>
#include <map>

#include "sonoforge/random.hpp"

namespace sonoforge {

struct ExecutionPlan::NodeSlot {
    size_t graph_index = 0;
    std::unique_ptr<IDspNode> node;
    bool enabled = true;
    bool is_output = false;

    std::vector<std::vector<float>> out_storage;      // per audio output port (planar)
    std::vector<std::vector<float*>> out_ptrs;        // per port: channel pointers
    std::vector<AudioBlockView> out_views;
    std::vector<std::vector<const float*>> in_ptrs;   // per audio input port
    std::vector<ConstAudioBlockView> in_views;
    std::vector<size_t> input_sums;                   // indices into ExecutionPlan::input_sums_

    std::vector<ParameterEvent> param_events;
    std::vector<TriggerEvent> trigger_events;
    std::vector<ParameterEvent> live_params;          // pending live events (offset 0, next block)
    std::vector<TriggerEvent> live_triggers;
    size_t live_param_capacity = kMaxLiveEventsPerNode;
    size_t param_capacity = 0;                        // reserved size of param_events

    // Last value sent for each parameter, to restore them after a guard reset.
    std::vector<float> sent_values;
    std::vector<uint8_t> sent;
};

struct ExecutionPlan::InputSum {
    std::vector<float> storage;                       // channels * max_block
    std::vector<float*> channels;
    std::vector<const std::vector<float*>*> sources;  // source port channel pointers
};

struct ExecutionPlan::AutomationCursor {
    size_t slot = 0;
    ResolvedAutomation track;
    size_t point_index = 0;
    double last_value = 0.0;
    // Ramped tracks (linear, parameter with smoothing) only:
    uint64_t segment_start = 0;  // the next segment covers (segment_start, end]
    bool detached = false;       // a live change moved the parameter off the curve
};

// A macro that is drawn again for live triggers.
struct ExecutionPlan::Variation {
    ResolvedVariation macro;
    struct Target {
        size_t slot = 0;
        bool overridden = false;  // set by hand: live draws leave it alone
        float compiled = 0.0f;
        float last = 0.0f;
    };
    std::vector<Target> targets;  // parallel to macro.targets
};

ExecutionPlan::~ExecutionPlan() = default;

std::unique_ptr<ExecutionPlan> ExecutionPlan::build(const ResolvedGraph& graph, uint32_t max_block_frames,
                                                    Diagnostics& diags) {
    if (max_block_frames == 0 || max_block_frames > 8192) {
        diags.error("E_PLAN_BLOCK_SIZE", "block size must be within [1, 8192]");
        return nullptr;
    }
    std::unique_ptr<ExecutionPlan> plan(new ExecutionPlan());
    plan->sample_rate_ = graph.audio.sample_rate;
    plan->output_channels_ = graph.audio.output_channels;
    plan->max_block_frames_ = max_block_frames;
    const uint32_t project_channels = graph.audio.output_channels;
    auto channels_of = [&](const PortDescriptor& p) {
        return p.channel_count == kProjectChannels ? project_channels : p.channel_count;
    };

    // Zero buffer large enough for any port.
    uint32_t max_channels = std::max<uint32_t>(2, project_channels);
    plan->zero_buffer_.assign(static_cast<size_t>(max_block_frames), 0.0f);
    plan->zero_channels_.assign(max_channels, plan->zero_buffer_.data());

    plan->master_.assign(project_channels, std::vector<float>(max_block_frames, 0.0f));
    for (auto& ch : plan->master_) plan->master_channels_.push_back(ch.data());

    // ---- node instances & output buffers (topological order) ------------------
    std::map<size_t, size_t> slot_of;  // graph node index -> slot index
    for (size_t gi : graph.topological_order) {
        const ResolvedNode& rn = graph.nodes[gi];
        auto slot = std::make_unique<NodeSlot>();
        slot->graph_index = gi;
        slot->enabled = rn.enabled;
        slot->is_output = gi == graph.output_node;
        NodeCreateContext ctx;
        ctx.node_seed = rn.seed;
        ctx.project_channels = project_channels;
        slot->node = rn.descriptor->factory ? rn.descriptor->factory(ctx) : nullptr;
        if (!slot->node) {
            diags.error("E_PLAN_FACTORY", "node factory failed for type '" + rn.descriptor->type + "'", "", rn.id);
            return nullptr;
        }
        for (size_t p = 0; p < rn.parameters.size(); ++p) {
            slot->node->set_initial_parameter(static_cast<uint32_t>(p), rn.parameters[p]);
        }
        if (!slot->node->prepare(graph.audio.sample_rate, max_block_frames)) {
            diags.error("E_PLAN_PREPARE", "node prepare() failed", "", rn.id);
            return nullptr;
        }
        for (const auto& port : rn.descriptor->ports) {
            if (port.kind != PortKind::Audio || port.is_input) continue;
            uint32_t ch = channels_of(port);
            slot->out_storage.emplace_back(static_cast<size_t>(ch) * max_block_frames, 0.0f);
        }
        for (auto& storage : slot->out_storage) {
            uint32_t ch = static_cast<uint32_t>(storage.size() / max_block_frames);
            std::vector<float*> ptrs;
            for (uint32_t c = 0; c < ch; ++c) ptrs.push_back(storage.data() + static_cast<size_t>(c) * max_block_frames);
            slot->out_ptrs.push_back(std::move(ptrs));
        }
        // Room for manual changes, a few draws of every varied parameter and
        // one full restore after a guard reset.
        size_t varied = 0;
        for (const auto& v : graph.variations) {
            for (const auto& t : v.targets) varied += t.node == gi ? 1 : 0;
        }
        slot->live_param_capacity = kMaxLiveEventsPerNode + 16 * varied;
        slot->param_capacity = kMaxEventsPerNodePerBlock + slot->live_param_capacity + rn.parameters.size();
        slot->param_events.reserve(slot->param_capacity);
        slot->trigger_events.reserve(kMaxEventsPerNodePerBlock + kMaxLiveEventsPerNode);
        slot->live_params.reserve(slot->live_param_capacity + rn.parameters.size());
        slot->live_triggers.reserve(kMaxLiveEventsPerNode);
        slot->sent_values.assign(rn.parameters.size(), 0.0f);
        slot->sent.assign(rn.parameters.size(), 0);
        slot_of[gi] = plan->slots_.size();
        plan->slots_.push_back(std::move(slot));
    }
    plan->output_slot_ = slot_of.at(graph.output_node);
    plan->slot_of_node_.assign(graph.nodes.size(), 0);
    for (const auto& [gi, si] : slot_of) plan->slot_of_node_[gi] = si;

    // ---- inputs -----------------------------------------------------------------
    // Group connections by destination (node, port).
    std::map<std::pair<size_t, size_t>, std::vector<const ResolvedConnection*>> by_input;
    for (const auto& c : graph.connections) by_input[{c.to_node, c.to_port}].push_back(&c);

    // Reserve so InputSum objects never move once pointers are taken.
    size_t sum_count = 0;
    for (const auto& [key, conns] : by_input) sum_count += conns.size() > 1 ? 1 : 0;
    plan->input_sums_.reserve(sum_count);

    for (auto& slot : plan->slots_) {
        const ResolvedNode& rn = graph.nodes[slot->graph_index];
        for (size_t pi = 0; pi < rn.descriptor->ports.size(); ++pi) {
            const auto& port = rn.descriptor->ports[pi];
            if (port.kind != PortKind::Audio || !port.is_input) continue;
            const uint32_t ch = channels_of(port);
            auto it = by_input.find({slot->graph_index, pi});
            if (it == by_input.end()) {
                slot->in_ptrs.emplace_back(plan->zero_channels_.begin(), plan->zero_channels_.begin() + ch);
                continue;
            }
            const auto& conns = it->second;
            auto source_ptrs = [&](const ResolvedConnection* c) -> const std::vector<float*>* {
                const auto& src_slot = plan->slots_[slot_of.at(c->from_node)];
                const auto* src_desc = graph.nodes[c->from_node].descriptor;
                uint32_t ordinal = src_desc->port_ordinal(c->from_port);
                return &src_slot->out_ptrs[ordinal];
            };
            if (conns.size() == 1) {
                const auto* src = source_ptrs(conns.front());
                slot->in_ptrs.emplace_back(src->begin(), src->end());
            } else {
                InputSum sum;
                sum.storage.assign(static_cast<size_t>(ch) * max_block_frames, 0.0f);
                for (uint32_t c = 0; c < ch; ++c) sum.channels.push_back(sum.storage.data() + static_cast<size_t>(c) * max_block_frames);
                for (const auto* c : conns) sum.sources.push_back(source_ptrs(c));
                slot->input_sums.push_back(plan->input_sums_.size());
                plan->input_sums_.push_back(std::move(sum));
                const auto& stored = plan->input_sums_.back();
                slot->in_ptrs.emplace_back(stored.channels.begin(), stored.channels.end());
            }
        }
    }

    // Views (built last so that pointer arrays are stable).
    for (size_t si = 0; si < plan->slots_.size(); ++si) {
        auto& slot = plan->slots_[si];
        for (auto& ptrs : slot->in_ptrs) {
            slot->in_views.push_back(ConstAudioBlockView{ptrs.data(), static_cast<uint32_t>(ptrs.size()), 0});
        }
        if (slot->is_output) {
            slot->out_views.push_back(AudioBlockView{plan->master_channels_.data(), project_channels, 0});
        } else {
            for (auto& ptrs : slot->out_ptrs) {
                slot->out_views.push_back(AudioBlockView{ptrs.data(), static_cast<uint32_t>(ptrs.size()), 0});
            }
        }
    }

    // ---- events & automation -----------------------------------------------------
    plan->events_ = graph.events;
    for (auto& e : plan->events_) {
        e.node = slot_of.at(e.node);  // remap to slot index
        if (plan->compiled_event_ids_.size() <= e.order) plan->compiled_event_ids_.resize(e.order + 1, 0);
        plan->compiled_event_ids_[e.order] = e.event_id;
    }
    for (const auto& a : graph.automation) {
        AutomationCursor cur;
        cur.slot = slot_of.at(a.node);
        cur.track = a;
        plan->last_automation_frame_ =
            std::max(plan->last_automation_frame_, static_cast<uint64_t>(a.points.back().frame));
        plan->automation_.push_back(std::move(cur));
    }
    for (const auto& v : graph.variations) {
        Variation pv;
        pv.macro = v;
        for (const auto& t : v.targets) {
            const float value = static_cast<float>(t.value_for(v.compiled_value));
            pv.targets.push_back(Variation::Target{slot_of.at(t.node), false, value, value});
        }
        plan->variations_.push_back(std::move(pv));
    }
    // Long enough not to click on a sound that is still ringing, short enough
    // to be over before the attack of the new hit has built up.
    plan->variation_ramp_frames_ = std::max(1u, static_cast<uint32_t>(std::lround(graph.audio.sample_rate * 0.001)));

    plan->reset();
    return plan;
}

bool ExecutionPlan::add_live_parameter(size_t node, uint32_t parameter_index, float value) noexcept {
    if (node >= slot_of_node_.size()) return false;
    auto& slot = *slots_[slot_of_node_[node]];
    if (slot.live_params.size() >= slot.live_param_capacity) {
        ++dropped_events_;
        return false;
    }
    slot.live_params.push_back(ParameterEvent{parameter_index, live_offset_, value});
    const size_t slot_index = slot_of_node_[node];
    for (auto& a : automation_) {
        if (a.slot == slot_index && a.track.parameter_index == parameter_index) a.detached = true;
    }
    for (auto& v : variations_) {
        for (size_t t = 0; t < v.targets.size(); ++t) {
            if (v.targets[t].slot == slot_index && v.macro.targets[t].parameter_index == parameter_index) {
                v.targets[t].overridden = true;
            }
        }
    }
    return true;
}

// Draws every varied macro from (macro seed, stream_tag) and queues the
// parameters that changed at the current live offset.
void ExecutionPlan::draw_variations(uint64_t stream_tag, uint32_t ramp_frames) noexcept {
    for (auto& v : variations_) {
        const double macro = v.macro.draw(derive_seed(v.macro.seed, stream_tag));
        for (size_t t = 0; t < v.targets.size(); ++t) {
            auto& target = v.targets[t];
            if (target.overridden) continue;
            const float value = static_cast<float>(v.macro.targets[t].value_for(macro));
            if (value == target.last) continue;
            auto& slot = *slots_[target.slot];
            if (slot.live_params.size() >= slot.live_param_capacity) {
                ++dropped_events_;
                continue;
            }
            slot.live_params.push_back(
                ParameterEvent{v.macro.targets[t].parameter_index, live_offset_, value, ramp_frames});
            target.last = value;
        }
    }
}

bool ExecutionPlan::add_live_trigger(size_t node, uint32_t event_port_ordinal, uint64_t event_id) noexcept {
    if (node >= slot_of_node_.size()) return false;
    auto& slot = *slots_[slot_of_node_[node]];
    if (slot.live_triggers.size() >= kMaxLiveEventsPerNode) {
        ++dropped_events_;
        return false;
    }
    if (!variations_.empty() && !(live_trigger_at_offset_ && live_event_id_ == event_id)) {
        if (live_trigger_at_offset_) ++live_offset_;
        draw_variations(event_id, variation_ramp_frames_);
        live_trigger_at_offset_ = true;
        live_event_id_ = event_id;
    }
    slot.live_triggers.push_back(TriggerEvent{event_port_ordinal, live_offset_, event_id});
    return true;
}

void ExecutionPlan::reset(uint64_t take) noexcept {
    for (auto& slot : slots_) {
        slot->node->reset();
        slot->live_params.clear();
        slot->live_triggers.clear();
        std::fill(slot->sent.begin(), slot->sent.end(), uint8_t{0});
    }
    for (auto& a : automation_) {
        a.point_index = 0;
        a.last_value = a.track.value_at(0);
        a.segment_start = static_cast<uint64_t>(a.track.points.front().frame);
        a.detached = false;
    }
    next_event_ = 0;
    position_ = 0;
    dropped_events_ = 0;
    live_offset_ = 0;
    live_trigger_at_offset_ = false;
    for (auto& v : variations_) {
        for (auto& t : v.targets) {
            t.overridden = false;
            t.last = t.compiled;
        }
    }

    const uint64_t take_tag = derive_seed(hash_string("take"), take);
    if (take != 0) draw_variations(take_tag, 1);
    last_scheduled_frame_ = last_automation_frame_;
    for (auto& e : events_) {
        e.event_id = compiled_event_ids_[e.order];
        if (take != 0) e.event_id = derive_seed(e.event_id, take_tag);
        e.frame = e.jittered_frame(take != 0 ? derive_seed(e.jitter_seed, take_tag) : e.jitter_seed);
        last_scheduled_frame_ = std::max(last_scheduled_frame_, e.frame);
    }
    // `order` makes the order total, so the (allocation free) unstable sort is enough.
    std::sort(events_.begin(), events_.end(), [](const ResolvedEvent& a, const ResolvedEvent& b) {
        return a.frame != b.frame ? a.frame < b.frame : a.order < b.order;
    });
}

namespace {

// True when no sample is NaN / Inf (exponent bits all set). Vectorises.
bool all_finite(const float* x, uint32_t n) noexcept {
    uint32_t bad = 0;
    for (uint32_t i = 0; i < n; ++i) bad |= (std::bit_cast<uint32_t>(x[i]) & 0x7f800000u) == 0x7f800000u ? 1u : 0u;
    return bad == 0;
}

// Moves live events with offset < frames to `out`; later ones stay queued,
// re-based to the next block.
template <typename Event>
void take_live_events(std::vector<Event>& live, std::vector<Event>& out, uint32_t frames) noexcept {
    size_t kept = 0;
    for (Event e : live) {
        if (e.frame_offset < frames) {
            out.push_back(e);
        } else {
            e.frame_offset -= frames;
            live[kept++] = e;
        }
    }
    live.resize(kept);
}

// Stable insertion sort by frame_offset (allocation free; queues are small and
// usually sorted already).
template <typename Event>
void sort_events(std::vector<Event>& v) noexcept {
    for (size_t i = 1; i < v.size(); ++i) {
        Event e = v[i];
        size_t j = i;
        while (j > 0 && v[j - 1].frame_offset > e.frame_offset) {
            v[j] = v[j - 1];
            --j;
        }
        v[j] = e;
    }
}
}  // namespace

// Automation of a parameter without smoothing (or stepped automation): the
// value at every absolute grid frame and at exact point frames.
void ExecutionPlan::run_automation(AutomationCursor& a, uint64_t block_start, uint64_t block_end) noexcept {
    auto& slot = *slots_[a.slot];
    const auto& pts = a.track.points;
    uint64_t f = block_start;
    while (true) {
        while (a.point_index < pts.size() && static_cast<uint64_t>(pts[a.point_index].frame) < f) ++a.point_index;
        uint64_t grid = ((f + kAutomationGridFrames - 1) / kAutomationGridFrames) * kAutomationGridFrames;
        uint64_t cand = grid;
        if (a.point_index < pts.size()) cand = std::min(cand, static_cast<uint64_t>(pts[a.point_index].frame));
        if (cand >= block_end) break;
        const double v = a.track.value_at(static_cast<int64_t>(cand));
        if (v != a.last_value) {
            if (slot.param_events.size() < slot.param_capacity) {
                slot.param_events.push_back(ParameterEvent{a.track.parameter_index,
                                                           static_cast<uint32_t>(cand - block_start),
                                                           static_cast<float>(v)});
            } else {
                ++dropped_events_;
            }
            a.last_value = v;
        }
        f = cand + 1;
    }
}

// Linear automation of a smoothed parameter, as straight segments (s, e]
// between consecutive grid / point frames. The parameter holds value(s) on
// frame s; the event on frame s + 1 asks for value(e) after e - s frames, which
// makes frame s + k take exactly value(s + k).
//
// After a live change the parameter is off the curve. It then joins the curve
// again over its own smoothing time, aiming at where the curve will be.
void ExecutionPlan::run_ramped_automation(AutomationCursor& a, uint64_t block_start, uint64_t block_end) noexcept {
    auto& slot = *slots_[a.slot];
    const auto& pts = a.track.points;
    const auto last_frame = static_cast<uint64_t>(pts.back().frame);
    while (a.segment_start < last_frame && a.segment_start + 1 < block_end) {
        const uint64_t s = a.segment_start;
        while (a.point_index < pts.size() && static_cast<uint64_t>(pts[a.point_index].frame) <= s) ++a.point_index;
        uint64_t e = (s / kAutomationGridFrames + 1) * kAutomationGridFrames;
        if (a.point_index < pts.size()) e = std::min(e, static_cast<uint64_t>(pts[a.point_index].frame));
        double v = a.track.value_at(static_cast<int64_t>(e));
        if (v != a.last_value) {
            if (a.detached) {
                e = std::max(e, s + a.track.smoothing_frames);
                v = a.track.value_at(static_cast<int64_t>(e));
                a.detached = false;
            }
            const uint64_t start = std::max(s + 1, block_start);
            if (slot.param_events.size() < slot.param_capacity) {
                slot.param_events.push_back(ParameterEvent{a.track.parameter_index,
                                                           static_cast<uint32_t>(start - block_start),
                                                           static_cast<float>(v),
                                                           static_cast<uint32_t>(e + 1 - start)});
            } else {
                ++dropped_events_;
            }
            a.last_value = v;
        }
        a.segment_start = e;
    }
}

// Silences a node that produced NaN / Inf, resets it and queues the parameter
// values it had, so that it carries on from a clean state.
void ExecutionPlan::recover_non_finite(NodeSlot& slot, uint32_t frames) noexcept {
    for (auto& v : slot.out_views) {
        for (uint32_t c = 0; c < v.channel_count; ++c) std::memset(v.channels[c], 0, sizeof(float) * frames);
    }
    slot.node->reset();
    // In front of live events that are already waiting (capacity is reserved).
    for (size_t p = slot.sent.size(); p-- > 0;) {
        if (slot.sent[p] == 0 || slot.live_params.size() >= slot.live_params.capacity()) continue;
        slot.live_params.insert(slot.live_params.begin(),
                                ParameterEvent{static_cast<uint32_t>(p), 0, slot.sent_values[p], 1});
    }
    ++non_finite_resets_;
    last_non_finite_node_ = slot.graph_index;
}

void ExecutionPlan::process_block(uint32_t frames, float* const* out) noexcept {
    frames = std::min(frames, max_block_frames_);
    if (frames == 0) return;
    const uint64_t block_start = position_;
    const uint64_t block_end = block_start + frames;

    for (auto& slot : slots_) {
        slot->param_events.clear();
        slot->trigger_events.clear();
        // Live events first: offset 0, before scheduled events at the same offset.
        take_live_events(slot->live_params, slot->param_events, frames);
        take_live_events(slot->live_triggers, slot->trigger_events, frames);
    }
    if (live_offset_ >= frames) {
        live_offset_ -= frames;
    } else {
        live_offset_ = 0;
        live_trigger_at_offset_ = false;
    }

    // Trigger events in [block_start, block_end).
    while (next_event_ < events_.size() && events_[next_event_].frame < block_end) {
        const auto& e = events_[next_event_++];
        auto& slot = *slots_[e.node];
        const uint32_t offset = e.frame > block_start ? static_cast<uint32_t>(e.frame - block_start) : 0u;
        if (slot.trigger_events.size() < kMaxEventsPerNodePerBlock + kMaxLiveEventsPerNode) {
            slot.trigger_events.push_back(TriggerEvent{e.event_port_ordinal, offset, e.event_id});
        } else {
            ++dropped_events_;
        }
    }

    for (auto& a : automation_) {
        if (!a.track.step && a.track.smoothing_frames > 0) run_ramped_automation(a, block_start, block_end);
        else run_automation(a, block_start, block_end);
    }
    for (auto& slot : slots_) {
        sort_events(slot->param_events);
        sort_events(slot->trigger_events);
    }

    // Run nodes in topological order.
    for (size_t si = 0; si < slots_.size(); ++si) {
        auto& slot = *slots_[si];
        for (auto& v : slot.in_views) v.frame_count = frames;
        for (auto& v : slot.out_views) v.frame_count = frames;
        if (!slot.enabled) {
            for (auto& v : slot.out_views) {
                for (uint32_t c = 0; c < v.channel_count; ++c) std::memset(v.channels[c], 0, sizeof(float) * frames);
            }
            continue;
        }
        // Sum multi-input ports now: all sources are upstream and already ran.
        for (size_t sum_index : slot.input_sums) {
            auto& sum = input_sums_[sum_index];
            for (size_t c = 0; c < sum.channels.size(); ++c) {
                float* dst = sum.channels[c];
                std::memset(dst, 0, sizeof(float) * frames);
                for (const auto* src : sum.sources) {
                    const float* s = (*src)[c];
                    for (uint32_t i = 0; i < frames; ++i) dst[i] += s[i];
                }
            }
        }
        ProcessContext ctx;
        ctx.sample_rate = sample_rate_;
        ctx.frame_count = frames;
        ctx.absolute_frame = block_start;
        ctx.parameter_events = std::span<const ParameterEvent>(slot.param_events.data(), slot.param_events.size());
        ctx.trigger_events = std::span<const TriggerEvent>(slot.trigger_events.data(), slot.trigger_events.size());
        NodeIO io;
        io.audio_inputs = std::span<const ConstAudioBlockView>(slot.in_views.data(), slot.in_views.size());
        io.audio_outputs = std::span<const AudioBlockView>(slot.out_views.data(), slot.out_views.size());
        slot.node->process(ctx, io);
        if (!non_finite_guard_) continue;
        for (const auto& e : slot.param_events) {
            if (e.parameter_index >= slot.sent.size()) continue;
            slot.sent[e.parameter_index] = 1;
            slot.sent_values[e.parameter_index] = e.value;
        }
        bool finite = true;
        for (const auto& v : slot.out_views) {
            for (uint32_t c = 0; c < v.channel_count; ++c) finite = finite && all_finite(v.channels[c], frames);
        }
        if (!finite) recover_non_finite(slot, frames);
    }

    for (uint32_t c = 0; c < output_channels_; ++c) {
        std::memcpy(out[c], master_channels_[c], sizeof(float) * frames);
    }
    position_ = block_end;
}

}  // namespace sonoforge
