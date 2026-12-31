// Faults a test asks of the Metal backend: what Metal answers when the kernel has no shared event or no command buffer left.
#pragma once

#include <cstdint>
#include <string_view>

namespace jage::rhi::metal_faults {

// The next `count` shared events a device asks for at its creation come back nil.
void fail_shared_events(std::uint32_t count) noexcept;
// The next `count` command buffers `submit` asks a queue for itself (a cross-queue wait, the signal of a submit without lists) come back nil.
void fail_submit_buffers(std::uint32_t count) noexcept;
// The next `count` submissions of any Metal device in the process find the submit gate closed, as an app that ends in the background does.
void refuse_submits(std::uint32_t count) noexcept;
// The next `count` upload batches end as a command buffer that failed on the GPU: no signal of their value, an error at their completion.
void fail_batches(std::uint32_t count) noexcept;
// The GPU-side waits for an upload batch the devices of the process encoded ahead of a submit's lists.
[[nodiscard]] std::uint64_t batch_waits() noexcept;
// The next graphics submit of any Metal device first waits on the GPU for an event only release_held_queue signals (from the CPU):
// a queue busy for as long as a test wants, whatever the GPU's speed. The release also drops a hold no submit took yet.
void hold_next_graphics_submit() noexcept;
void release_held_queue() noexcept;
// Releases the oldest hold alone: two held submits keep the queue from what follows them for longer than one GPU wait may last.
void release_oldest_hold() noexcept;
// Process-wide, the first creation on any thread takes it: the next graphics pipeline any Metal device creates gets a fragment stage that reads a vertex output no vertex stage writes: the link refuses it.
void refuse_next_graphics_pipeline() noexcept;

// The next `count` submits drop their lists' buffers, count a failure and leave their timeline value unsignalled with nothing in flight.
void drop_submits_unsignalled(std::uint32_t count, bool recovery = false) noexcept;

enum class ListFailure : std::uint8_t { None, Recovery, SubmissionsIgnored, Hang };
// The next `count` list submits skip encoding their timeline signal and run their completion handler as a failed buffer of `kind`.
void fail_list_submits(std::uint32_t count, ListFailure kind = ListFailure::Recovery) noexcept;
// Each number ("60,61", counted from this call on, a refused submit not) hangs the first submit from it on that comes after the pause of the hang before;
// a device's creation reads JAGE_METAL_HANG_AT_SUBMIT into it, for a whole process under test.
void hang_at_submits(std::string_view numbers) noexcept;
// Unlinks the next shared pipeline archive during load_pipeline_archives (after private staging by default, or before staging).
void unlink_next_archive_on_load(bool before_stage = false) noexcept;
void clear_unlink_archive_on_load() noexcept;

}  // namespace jage::rhi::metal_faults
