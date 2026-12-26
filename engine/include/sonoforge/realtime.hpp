#pragma once
// Real-time engine: the audio-thread side of SonoForge (V0.4 preview / games).
//
// Threading model (docs/architecture.md, "实时引擎"):
//   * One control thread calls load(), set_parameter(), trigger(), restart()
//     and collect_garbage(). These may allocate and validate.
//   * One audio thread calls process(). It never allocates, locks, blocks,
//     throws or frees memory.
//   * load() builds a complete ExecutionPlan on the control thread and
//     publishes it through an atomic pointer; the audio thread picks it up at
//     the next block boundary. The replaced plan is handed back through a
//     lock-free queue and deleted later on the control thread
//     (collect_garbage(), also called by load()).
//   * Parameter changes and triggers travel through a bounded SPSC queue and
//     are applied at the start of the next block. Commands carry the plan
//     generation they were resolved against; commands for a superseded plan
//     are dropped (and counted).
//   * A node that outputs NaN / Inf is silenced for that block and reset, so
//     one bad state never sticks or reaches the host; stats() counts it.
//
// Take-to-take variation: every trigger() has its own event_id, which seeds the
// per-event randomness inside nodes and a new draw of all macros with
// `variation`. restart(take) does the same for the project's scheduled events.

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <type_traits>
#include <vector>

#include "sonoforge/diagnostics.hpp"
#include "sonoforge/execution_plan.hpp"
#include "sonoforge/project.hpp"
#include "sonoforge/registry.hpp"
#include "sonoforge/validator.hpp"

namespace sonoforge {

// Bounded lock-free single-producer / single-consumer ring buffer.
template <typename T, size_t Capacity>
class SpscQueue {
    static_assert(Capacity >= 2 && (Capacity & (Capacity - 1)) == 0, "Capacity must be a power of two");
    static_assert(std::is_trivially_copyable_v<T>, "SpscQueue holds trivially copyable values");

public:
    // Producer side. Returns false when full.
    bool push(const T& value) noexcept {
        const size_t head = head_.load(std::memory_order_relaxed);
        const size_t tail = tail_.load(std::memory_order_acquire);
        if (head - tail >= Capacity) return false;
        items_[head & (Capacity - 1)] = value;
        head_.store(head + 1, std::memory_order_release);
        return true;
    }

    // Consumer side. Returns false when empty.
    bool pop(T& out) noexcept {
        const size_t tail = tail_.load(std::memory_order_relaxed);
        const size_t head = head_.load(std::memory_order_acquire);
        if (tail == head) return false;
        out = items_[tail & (Capacity - 1)];
        tail_.store(tail + 1, std::memory_order_release);
        return true;
    }

    // Approximate (exact when called from either single side while the other is idle).
    size_t size() const noexcept {
        return head_.load(std::memory_order_acquire) - tail_.load(std::memory_order_acquire);
    }
    static constexpr size_t capacity() noexcept { return Capacity; }

private:
    alignas(64) std::atomic<size_t> head_{0};
    alignas(64) std::atomic<size_t> tail_{0};
    std::array<T, Capacity> items_{};
};

struct RealtimeStats {
    uint64_t frames_processed = 0;
    uint64_t plan_swaps = 0;
    uint64_t commands_applied = 0;
    uint64_t commands_dropped = 0;  // queue full, stale generation or live queue full
    uint64_t non_finite_resets = 0; // blocks in which a node produced NaN / Inf and was silenced + reset
};

class RealtimeEngine {
public:
    // `max_block_frames`: largest block process() will be asked for at once
    // (larger requests are split internally).
    explicit RealtimeEngine(const NodeRegistry& registry = default_registry(), uint32_t max_block_frames = 512);
    ~RealtimeEngine();
    RealtimeEngine(const RealtimeEngine&) = delete;
    RealtimeEngine& operator=(const RealtimeEngine&) = delete;

    // ---- control thread -------------------------------------------------------
    // Validates and compiles `project`, then publishes it. The audio thread
    // switches at its next block boundary; scheduled project events and
    // automation start from frame 0 of the new plan.
    bool load(const Project& project, Diagnostics& diags, const ValidationOptions& options = {});

    // Live parameter change (non-static parameters only). Value in the
    // project-file domain: number, bool or enum option string.
    bool set_parameter(const std::string& node_id, const std::string& parameter_id, const Json& value,
                       std::string* error = nullptr);
    // Live trigger on an event input port. event_id defaults to an internal
    // counter so each live hit gets its own random stream.
    bool trigger(const std::string& node_id, const std::string& port_id,
                 std::optional<uint64_t> event_id = std::nullopt, std::string* error = nullptr);
    // Restarts the current plan from frame 0 (resets node state and schedules).
    // take 0 repeats the compiled performance exactly; other takes draw macro
    // variation, event jitter and per-event randomness again (see
    // ExecutionPlan::reset). For new node-level noise as well, change
    // project.seed and load() again.
    bool restart(uint64_t take = 0);

    // Deletes plans the audio thread has retired. Returns how many were freed.
    size_t collect_garbage();

    bool has_plan() const noexcept { return generation_ != 0; }
    uint32_t output_channels() const noexcept { return output_channels_; }
    double sample_rate() const noexcept { return sample_rate_; }

    // ---- audio thread -----------------------------------------------------------
    // Renders `frames` frames into `channels` planar buffers (any frame count;
    // split internally). Host channels beyond the plan's output are zeroed;
    // plan channels beyond the host's are discarded. Silence when no plan.
    void process(float* const* out, uint32_t channels, uint32_t frames) noexcept;

    // Audio thread only: output channels of the plan currently playing (0 = none).
    uint32_t audio_output_channels() const noexcept {
        return current_ ? current_->plan->output_channels() : 0;
    }

    // Safe to read from any thread (relaxed counters).
    RealtimeStats stats() const noexcept;

    // Control thread: id of the node of the current project that last produced
    // NaN / Inf; empty when there was none since load().
    std::string last_non_finite_node() const;

private:
    enum class CommandType : uint8_t { Parameter, Trigger, Restart };
    struct Command {
        CommandType type;
        uint64_t generation;
        uint32_t node;
        uint32_t index;     // parameter index or event port ordinal
        float value;
        uint64_t event_id;
    };
    struct PlanBox {
        std::unique_ptr<ExecutionPlan> plan;
        uint64_t generation = 0;
    };
    static constexpr uint32_t kMaxChannels = 8;
    static constexpr size_t kCommandCapacity = 4096;
    static constexpr size_t kRetireCapacity = 64;

    bool push_command(const Command& c);

    const NodeRegistry& registry_;
    const uint32_t max_block_frames_;

    // Control-thread state.
    std::optional<ResolvedGraph> graph_;  // graph of the most recently loaded plan
    uint64_t generation_ = 0;
    uint64_t next_event_id_ = uint64_t{1} << 40;
    uint32_t output_channels_ = 0;
    double sample_rate_ = 0.0;

    // Hand-off.
    std::atomic<PlanBox*> pending_{nullptr};
    SpscQueue<PlanBox*, kRetireCapacity> retired_;
    SpscQueue<Command, kCommandCapacity> commands_;

    // Audio-thread state.
    PlanBox* current_ = nullptr;
    Command deferred_{};          // first command whose plan is not swapped in yet
    bool has_deferred_ = false;
    std::vector<float> scratch_;                  // kMaxChannels x max_block_frames, allocated up front
    std::array<float*, kMaxChannels> channel_ptrs_{};

    // Counters.
    std::atomic<uint64_t> frames_processed_{0};
    std::atomic<uint64_t> plan_swaps_{0};
    std::atomic<uint64_t> commands_applied_{0};
    std::atomic<uint64_t> commands_dropped_{0};
    std::atomic<uint64_t> non_finite_resets_{0};
    std::atomic<uint64_t> non_finite_where_{0};  // generation << 24 | (node index + 1); 0 = none
};

}  // namespace sonoforge
