#pragma once
// What the tests read of a Vulkan device beside the RHI interface; no Vulkan header needed.
#include <cstdint>

#include "jage/rhi/rhi.hpp"

namespace jage::rhi {

struct VulkanMemoryStats {
    std::uint32_t device_memories = 0;  // live vkAllocateMemory objects
    std::uint32_t blocks = 0;           // shared blocks among them, the rest are dedicated
    std::uint32_t ranges = 0;           // buffers and images placed in the shared blocks, the upload batches' staging left out
    std::uint32_t staging_ranges = 0;   // the upload batches' staging in the shared blocks, pending or in flight
    std::uint64_t block_bytes = 0, used_bytes = 0;
};

struct VulkanDeviceReport {
    bool validation_layer = false;           // VK_LAYER_KHRONOS_validation is enabled on the instance
    std::uint64_t validation_messages = 0;   // warnings and errors the layer reported so far
    std::uint32_t api_version = 0;           // the physical device's
    bool null_descriptors = false;           // a released heap element takes a null descriptor (manual 08, "Released indices")
    std::uint32_t queues = 0;                // VkQueues behind the three RHI queues
    std::uint64_t images_acquired = 0;        // swapchain images vkAcquireNextImageKHR handed out
    std::uint64_t pass_dependencies = 0;      // memory dependencies on its attachments begin_render_pass recorded ahead of a pass
    std::uint64_t first_use_transitions = 0;  // barriers that moved a swapchain image out of UNDEFINED, an image's first use since its swapchain was built
    std::uint32_t graphics_family = 0;
    bool transfer = false, sync_validation = false;
    std::uint64_t transfer_submits = 0, graphics_copies = 0;
    std::uint64_t acquired_ranges = 0, pending_ranges = 0;
    VulkanMemoryStats memory;
};

// False when `device` is no Vulkan device.
[[nodiscard]] bool vulkan_device_report(const Device& device, VulkanDeviceReport& out);
// Validation messages of every Vulkan device of the process so far.
[[nodiscard]] std::uint64_t vulkan_validation_messages_in_process() noexcept;

}  // namespace jage::rhi
