#pragma once
// The OpenGL ES device's counters for tests and rhi-info (manual 08, "OpenGL ES device").
#include <cstdint>
#include <vector>

#include "jage/rhi/rhi.hpp"

namespace jage::rhi {

struct GlesStats {
    std::uint64_t programs_linked = 0;       // linked from text
    std::uint64_t programs_from_binary = 0;  // taken from a program binary of the pipeline cache
    std::uint64_t binaries_refused = 0;      // binaries the driver did not take: linked from text instead
    std::uint64_t capture_relinked = 0;      // of them, capture programs whose binary came back without its captured outputs
    // the programs' time by step: stage compiles with their status, link or binary load to its status, binary retrieval, the adoption on jage-gl
    std::int64_t link_compile_ns = 0, link_link_ns = 0, link_binary_ns = 0, link_adopt_ns = 0;
    std::uint64_t link_text_bytes = 0, link_binary_bytes = 0;  // over the programs linked from text: their stored stage texts, the binaries retrieved
    std::int64_t link_call_ns = 0;          // jage-gl's own time in compile and link calls: 0 while link workers run
    std::uint32_t link_workers = 0;         // link workers running now: 0, 1 or 2
    std::uint32_t link_jobs_queued = 0;     // links waiting in the workers' lanes now
    std::uint32_t link_jobs_held = 0;       // links a worker is inside now (its delay of JAGE_GLES_LINK_DELAY_MS included)
    std::uint64_t links_on_workers = 0;     // programs a link worker made and jage-gl adopted
    std::uint64_t links_inline = 0;         // programs jage-gl compiled, linked or loaded itself
    std::uint64_t links_needed = 0;         // of the worker links, those of the needed lane
    std::uint64_t handovers_refused = 0;    // worker programs that were not linked in jage-gl's context: the workers retire
    // the queued time of the worker links, the longest of a needed one, and what starting the workers cost jage-gl
    std::int64_t link_wait_ns = 0, link_needed_wait_max_ns = 0, link_worker_start_ns = 0;
    std::uint64_t pack_writes = 0, pack_writes_late = 0;  // buffer versions written to a pack texture; of them after a draw of the submit bound it
    std::uint64_t framebuffer_binds = 0;  // binds that changed the framebuffer: each switch away from one with draws flushes its tiles
    std::uint64_t timestamps_resolved = 0, timestamps_disjoint = 0, timestamps_unavailable = 0;  // resolve_timestamps: read, refused by GPU_DISJOINT, a result not written yet
    std::uint64_t record_bytes = 0;          // storage-buffer bytes written into record textures
    std::uint64_t draws_skipped = 0;         // draws an rhi error refused at record time or at the submit
    std::uint32_t version_major = 0, version_minor = 0;  // the version the driver's context reports; the class is Capabilities::device_class
};
// Zero for a device of another backend.
[[nodiscard]] GlesStats gles_stats(const Device& device) noexcept;
// The units the last draw's program reads: each the GL texture name its sampler's target holds and the GL sampler name; for tests.
struct GlesUnit { std::uint32_t texture = 0, sampler = 0, target = 0; };
[[nodiscard]] std::uint32_t gles_bound_units(const Device& device, GlesUnit* out, std::uint32_t capacity) noexcept;
// The GL texture name the device's binding shadow holds on draw unit `unit` for the slot type `type` (its target); for tests.
[[nodiscard]] std::uint32_t gles_unit_texture(const Device& device, std::uint32_t unit, std::uint32_t type) noexcept;
// Makes the next resolve_timestamps see GL_GPU_DISJOINT_EXT set, as a driver that changed its clock does; for tests.
void gles_mark_disjoint(Device& device) noexcept;
// Marks the device lost on jage-gl as a lost context does: queued links are answered, workers end their jobs; for tests.
void gles_mark_lost(Device& device);
// Lowers the uniform blocks a stage may take below the driver's limits; for tests of the budget on drivers with more.
void gles_limit_uniform_blocks(Device& device, std::uint32_t vertex, std::uint32_t fragment) noexcept;
// The RGBA8 pixels of a headless swapchain's pbuffer as its last present left them, rows from the top; false for a window surface. For tests.
[[nodiscard]] bool gles_swapchain_pixels(Device& device, SwapchainHandle swapchain, std::vector<std::uint8_t>& out, std::uint32_t& width, std::uint32_t& height);
// The GL name of a texture or sampler of a GL device, 0 otherwise; for tests.
[[nodiscard]] std::uint32_t gles_texture_name(const Device& device, TextureHandle texture) noexcept;
[[nodiscard]] std::uint32_t gles_sampler_name(const Device& device, SamplerHandle sampler) noexcept;

}  // namespace jage::rhi
