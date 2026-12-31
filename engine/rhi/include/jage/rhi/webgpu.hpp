#pragma once
// The WebGPU device's start and its counters (manual 08, "WebGPU device"); the device exists in builds with JAGE_RHI_WEBGPU.
#include <cstdint>
#include <string>

#include "jage/rhi/rhi.hpp"

namespace jage::rhi::webgpu {

enum class Start : std::uint8_t { NotAsked, Pending, Ready, Failed };
// Asks the browser for an adapter and a device on the calling thread, the presenter; the answer arrives after the thread returned to its event loop.
void request_device();
// Ready: create_device with Backend::WebGpu takes the device; Failed: device_failure() names why.
[[nodiscard]] Start device_state() noexcept;
[[nodiscard]] std::string device_failure();
// The CSS selector of the canvas a swapchain draws into when SwapchainDesc::surface names none.
inline constexpr const char* kDefaultCanvas = "#canvas";

struct Stats {
    std::uint64_t submits = 0, bind_groups = 0, pipelines = 0, readbacks = 0, readbacks_done = 0, uncaptured_errors = 0;
    std::uint64_t queued_calls = 0;  // creates and destroys other threads handed to the presenter
    std::uint64_t draws_skipped = 0;  // draws and dispatches refused at replay: a sampler type's units ran out
};
// Remove pass reads bound by name from the current WebGPU list's slot table, even when a stage omits the binding.
void named_pass_textures(CommandList& list, std::span<const TextureHandle> textures);
// The pass trace (manual 08, "WebGPU device"): each pass a submit of its own, named when sent and when the browser has run it.
void set_pass_trace(bool on) noexcept;
// Zero for a device of another backend.
[[nodiscard]] Stats stats(const Device& device) noexcept;

}  // namespace jage::rhi::webgpu
