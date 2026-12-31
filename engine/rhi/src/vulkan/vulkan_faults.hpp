// Faults a test asks of the Vulkan backend.
#pragma once
#include <cstdint>
#include <vector>

namespace jage::rhi::vulkan_faults {

// The next graphics submit of any Vulkan device first waits for a timeline semaphore only release_held_queue signals (from the CPU):
// a queue busy for as long as a test wants, whatever the GPU's speed. The release also drops a hold no submit took yet.
void hold_next_graphics_submit() noexcept;
void release_held_queue() noexcept;
// The next submit of any Vulkan device in the process ends as VK_ERROR_DEVICE_LOST without reaching the driver.
void lose_device_at_next_submit() noexcept;
void fail_next_copy() noexcept;
void lose_at_copy_counter() noexcept;
void fail_copy_counter() noexcept;

struct TransferTrace {
    struct Barrier {
        std::uint64_t image;
        std::uint32_t mip, layer, from, to;
        bool release;
    };
    std::vector<Barrier> barriers;
    unsigned lists = 0, discarded = 0;
};
void trace_transfers(TransferTrace* trace) noexcept;
// Process-wide, the first creation on any thread takes it: the next graphics pipeline any Vulkan device creates fails with VK_ERROR_OUT_OF_DEVICE_MEMORY without reaching the driver:
// Vulkan leaves an invalid description undefined, so the refusal is a result a driver gives.
void refuse_next_graphics_pipeline() noexcept;

}  // namespace jage::rhi::vulkan_faults
