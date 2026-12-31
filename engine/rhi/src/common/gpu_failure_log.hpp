// What a backend knows of the command buffers its GPU failed; shared by the Metal backend, its tests and external backends.
#pragma once

#include <atomic>
#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

namespace jage::rhi {

// One command buffer that ended in error, as plain data (Metal fills it from the NSError).
struct CommandBufferFailure {
    struct Encoder {
        std::string label;
        std::string state;  // affected, pending, faulted or unknown
    };
    std::string label;
    long code = 0;
    std::string description;
    std::vector<Encoder> encoders;  // the encoders that did not complete
    double gpu_ms = 0;              // on the GPU before it ended, 0 unknown
    std::int64_t wall_ns = 0;       // when it was reported, 0 unknown
};

// A hang Metal names on this buffer, its own or another process's (manual 08).
[[nodiscard]] bool is_own_encoder_hang(const CommandBufferFailure& failure) noexcept;

// A failure of the GPU's own recovery class (manual 08).
[[nodiscard]] bool is_gpu_recovery(const CommandBufferFailure& failure) noexcept;

// The text of one failed command buffer for the rhi diagnostic.
[[nodiscard]] std::string describe_failure(const CommandBufferFailure& failure);
// 12:58:49.003 UTC of a wall time
[[nodiscard]] std::string time_of_day(std::int64_t wall_ns);

// The milliseconds between two stamps of a failed buffer, 0 where the end is none: a discarded buffer carries a start and an end centuries later.
[[nodiscard]] double failed_gpu_ms(double start_s, double end_s) noexcept;

// True when diagnostic text names the GPU's own recovery class (manual 08).
[[nodiscard]] bool names_gpu_recovery(std::string_view text) noexcept;

// The failures counted, the watched buffers still running and which failures deserve a diagnostic: a GPU restart fails every live buffer, up to 1024 per queue.
class GpuFailureLog {
public:
    static constexpr std::uint64_t kDescribed = 8;

    void begin_buffer() noexcept { in_flight_.fetch_add(1, std::memory_order_acq_rel); }
    void end_buffer() noexcept { in_flight_.fetch_sub(1, std::memory_order_acq_rel); }
    // Monotonic sequence ticket taken when a watched command buffer is committed.
    [[nodiscard]] std::uint64_t next_seq() noexcept { return next_seq_.fetch_add(1, std::memory_order_acq_rel) + 1; }
    // Records that a watched command buffer committed at `seq` completed without error, advancing the clean point.
    void record_completion(std::uint64_t seq) noexcept;
    // Counts one failure and returns what to emit: the failure for each of the first kDescribed, one line saying the rest is only counted for the next, then nothing.
    [[nodiscard]] std::string record(const CommandBufferFailure& failure);
    [[nodiscard]] std::uint64_t failures() const noexcept { return failures_.load(std::memory_order_acquire); }
    [[nodiscard]] std::uint64_t recovery_failures() const noexcept { return recovery_failures_.load(std::memory_order_acquire); }  // of failures(): the descriptions that name the GPU's recovery
    [[nodiscard]] std::uint64_t non_recovery_failures() const noexcept { return non_recovery_failures_.load(std::memory_order_acquire); }
    // True when a non-recovery failure occurred after the latest cleanly-completed buffer's commit sequence.
    [[nodiscard]] bool has_non_recovery_since_clean() const noexcept {
        return last_non_recovery_seq_.load(std::memory_order_acquire) > last_clean_seq_.load(std::memory_order_acquire);
    }
    // The whole of it for the end of a device: how many failed, how many of the recovery class, the first and the last with the time; empty without one.
    [[nodiscard]] std::string summary() const;
    [[nodiscard]] std::uint64_t in_flight() const noexcept { return in_flight_.load(std::memory_order_acquire); }

private:
    std::atomic<std::uint64_t> failures_{0};
    std::atomic<std::uint64_t> recovery_failures_{0};
    std::atomic<std::uint64_t> non_recovery_failures_{0};
    std::atomic<std::uint64_t> next_seq_{0};
    std::atomic<std::uint64_t> last_non_recovery_seq_{0};
    std::atomic<std::uint64_t> last_clean_seq_{0};
    std::atomic<std::uint64_t> in_flight_{0};
    std::atomic<std::int64_t> first_ns_{0};
    std::atomic<std::int64_t> last_ns_{0};
};

// A watched buffer that ended after its device was gone: counted here, its failure goes through one log for the whole process, so the cap of kDescribed holds for these too.
void count_orphaned_completion() noexcept;
[[nodiscard]] std::string record_orphaned_failure(const CommandBufferFailure& failure);
[[nodiscard]] std::uint64_t orphaned_completions() noexcept;
[[nodiscard]] std::uint64_t orphaned_failures() noexcept;

}  // namespace jage::rhi
