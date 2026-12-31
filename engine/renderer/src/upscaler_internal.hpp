// source: own, manual 15 "Upscalers"
#pragma once
// Private state for the two temporal upscalers.
#include <cstddef>
#include <cstdint>
#include <string>

#include "jage/rendergraph/graph.hpp"
#include "jage/renderer/upscaler.hpp"
#include "jage/rhi/rhi.hpp"
#include "shader_internal.hpp"

namespace jage::renderer {

// An empty reason means the XeSS library is available.
[[nodiscard]] std::string xess_library_refusal();

// All backends a graphics menu can select on the target.
[[nodiscard]] std::vector<shaders::CompileRequest> upscaler_census(rhi::Device& device);

// What FSR reads in one frame (Renderer::add_fsr): render-size inputs, the display size it writes.
struct FsrInputs {
    rendergraph::TextureId color;   // RGBA16F, HDR, pre-exposed
    rendergraph::TextureId depth;   // R32F linear view depth in metres, 0 where nothing drew
    rendergraph::TextureId motion;  // RGBA16F: rg uv per frame as current minus previous (y down, no jitter), a the reactive value
    std::uint32_t render_width = 0, render_height = 0, display_width = 0, display_height = 0;
    float jitter[2] = {0, 0};  // pixels, Jitter::pixels: the projection moved by 2*px/w in x and -2*py/h in y
    float near_plane = 0.1f, far_plane = 1000.0f, tan_half_fov_y = 1.0f, aspect = 1.0f;
    float delta_time = 1.0f / 60.0f;  // seconds
    float delta_pre_exposure = 1.0f;  // this frame's pre-exposure over the last frame's
    float jitter_phases = 8.0f;
    float sharpness = 0.0f;  // 0: no RCAS pass, else RCAS at this strength (0..1)
    bool reset = false;
};

// One XeSS context on a D3D12 device, made for a display size and a mode (upscaler_xess.cpp).
struct XessContext;

// Everything one execute reads; the textures are in the states the pass's reads and writes left them in.
struct XessFrame {
    rhi::TextureHandle color, depth, motion, mask, output;  // render size, depth as 0 near to 1 far, mask R8; output RGBA16F at display size
    std::uint32_t render_width = 0, render_height = 0;
    float jitter[2] = {0, 0};          // pixels, the projection's offset as XeSS's guide writes it
    float velocity_scale[2] = {1, 1};  // turns the motion texture's values into pixels from this frame to the last
    bool reset = false;
};

// Reuse the XeSS context while device, sizes and mode match.
[[nodiscard]] bool xess_prepare(XessContext*& context, rhi::Device& device, std::uint32_t display_width, std::uint32_t display_height,
                                std::uint32_t render_width, std::uint32_t render_height, UpscalerMode mode, std::string& error);
// Records XeSS's work into the list through the RHI's native escape; false with `error` when XeSS refuses.
[[nodiscard]] bool xess_execute(XessContext& context, rhi::CommandList& list, const XessFrame& frame, std::string& error);
// XeSS executes recorded on a thread other than the one that created the context.
[[nodiscard]] std::uint32_t xess_calls_elsewhere(XessContext* context) noexcept;
void xess_destroy(XessContext* context, bool in_flight = true) noexcept;
// A failed native call still owes the graph a full display-sized colour.
void xess_fallback(rhi::Device& device, rhi::CommandList& list, rhi::PipelineHandle pipeline, std::uint32_t slot,
                   rhi::TextureHandle color, rhi::TextureHandle output, std::uint32_t sampler, std::uint32_t width, std::uint32_t height);

// FSR 3.1's kernels (fsr3_*.slang) in dispatch order, then its clears.
enum class FsrKernel : std::uint8_t { PrepareInputs, LumaPyramid, LumaPyramidTail, ShadingChangePyramid, ShadingChange, PrepareReactivity, LumaInstability, Accumulate, AccumulateSharpen, Rcas, ClearR8, ClearR16F, ClearRGBA16F, ClearWords, Count };
inline constexpr std::size_t kFsrKernels = static_cast<std::size_t>(FsrKernel::Count);

// FSR 3.1's constants as fsr3_callbacks.slang's Fsr3Constants lays them out: 160 bytes.
struct FsrConstants {
    std::int32_t render_size[2] = {0, 0}, previous_render_size[2] = {0, 0}, upscale_size[2] = {0, 0}, previous_upscale_size[2] = {0, 0};
    std::int32_t max_render_size[2] = {0, 0}, max_upscale_size[2] = {0, 0};
    float device_to_view_depth[4] = {0, 0, 0, 0};
    float jitter[2] = {0, 0}, previous_jitter[2] = {0, 0}, motion_vector_scale[2] = {0, 0}, downscale_factor[2] = {0, 0}, motion_vector_jitter_cancellation[2] = {0, 0};
    float tan_half_fov = 0, jitter_sequence_length = 0, delta_time = 0, delta_pre_exposure = 1, view_space_to_meters = 1, frame_index = 0;
    float velocity_factor = 1, reactiveness_scale = 1, shading_change_scale = 1, accumulation_added_per_frame = 1.0f / 3.0f, min_disocclusion_accumulation = -1.0f / 3.0f;
    float pad[3] = {0, 0, 0};
};
static_assert(sizeof(FsrConstants) == 160, "FsrConstants mirrors Fsr3Constants");

// FSR kernels and persistent resources.
struct Renderer::UpscalerFsr {
    Shader kernels[kFsrKernels];
    rhi::PipelineHandle pipelines[kFsrKernels];
    bool ok = false;
    std::string error;  // the kernel or resource failure fsr_refusal names
    rhi::OffFrameBuild build;
    rhi::TextureHandle accumulation[2], luma[2], luma_history[2], upscaled[2], new_locks;
    rhi::ResourceState accumulation_state[2] = {}, luma_state[2] = {}, luma_history_state[2] = {}, upscaled_state[2] = {}, new_locks_state = {};
    rhi::BufferHandle frame_info;
    rhi::ResourceState frame_info_state = {};
    std::uint32_t render_width = 0, render_height = 0, display_width = 0, display_height = 0;
    bool first = true;                     // no frame ran on these textures: the clears of FSR's first execution
    std::uint32_t resource_frame = 0;      // FSR's resource frame index, 0..15, its parity picks each pair's side
    FsrConstants constants;
    std::uint64_t bytes = 0;
};

}  // namespace jage::renderer
