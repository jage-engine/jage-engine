// source: own, manual 15 "FSR"

// FSR 3.1 kernels and graph passes.
#include <algorithm>
#include <array>
#include <bit>
#include <cmath>
#include <cstring>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "jage/core/diagnostics.hpp"
#include "jage/core/profiler.hpp"
#include "jage/renderer/renderer.hpp"
#include "shader_internal.hpp"
#include "upscaler_internal.hpp"

namespace jage::renderer {

namespace r = jage::rhi;
namespace rg = jage::rendergraph;

namespace {
constexpr std::string_view kSharpenDefine = "FFX_FSR3UPSCALER_OPTION_APPLY_SHARPENING=1";
constexpr std::string_view kDeviceScopeDefine = "FSR3_DEVICE_SCOPE_ATOMICS=1";
constexpr std::uint32_t kGroup = 8, kRcasGroup = 16, kSpdTile = 64, kClearRow = 64, kResourceFrames = 16, kShadingChangeMips = 3;

struct KernelInfo {
    std::string_view file, entry;
    bool sharpen;
    std::array<std::string_view, 6> slots;  // parameters the kernel's code uses, each checked to exist after the build; other binds apply when reflected
};
constexpr std::array<KernelInfo, kFsrKernels> kKernels = {{
    {"fsr3_prepare_inputs.slang", "csPrepareInputs", false, {"gFsr", "gReconstructedDepthOut", "gDilatedMotionOut", "gDilatedDepthOut", "gFarthestDepthOut", "gCurrentLumaOut"}},
    {"fsr3_luma_pyramid.slang", "csLumaPyramid", false, {"gFsr", "gFrameInfo", "gLumaMip5", "gFarthestMip1Out", {}, {}}},
    {"fsr3_luma_pyramid.slang", "csLumaPyramidTail", false, {"gFrameInfo", "gLumaMip5", {}, {}, {}, {}}},
    {"fsr3_shading_change_pyramid.slang", "csShadingChangePyramid", false, {"gFsr", "gSpdMip0", "gSpdMip1", "gSpdMip2", {}, {}}},
    {"fsr3_shading_change.slang", "csShadingChange", false, {"gFsr", "gShadingChangeOut", {}, {}, {}, {}}},
    {"fsr3_prepare_reactivity.slang", "csPrepareReactivity", false, {"gFsr", "gReconstructedDepth", "gReactiveMasksOut", "gNewLocks", "gAccumulationOut", {}}},
    {"fsr3_luma_instability.slang", "csLumaInstability", false, {"gFsr", "gLumaHistoryOut", "gLumaInstabilityOut", {}, {}, {}}},
    {"fsr3_accumulate.slang", "csAccumulate", false, {"gFsr", "gHistoryOut", "gUpscaledOut", "gNewLocks", {}, {}}},
    {"fsr3_accumulate.slang", "csAccumulate", true, {"gFsr", "gHistoryOut", "gNewLocks", {}, {}, {}}},
    {"fsr3_rcas.slang", "csRcas", false, {"gFsr", "gUpscaledOut", {}, {}, {}, {}}},
    {"fsr3_clear.slang", "csClearR8", false, {"gClearR8", {}, {}, {}, {}, {}}},
    {"fsr3_clear.slang", "csClearR16F", false, {"gClearR16F", {}, {}, {}, {}, {}}},
    {"fsr3_clear.slang", "csClearRGBA16F", false, {"gClearRGBA16F", {}, {}, {}, {}, {}}},
    {"fsr3_clear.slang", "csClearWords", false, {"gClearWords", {}, {}, {}, {}, {}}},
}};
// The upstream headers test identifiers they never define (E15205).
const std::vector<std::string> kDisabledWarnings = {"15205"};

constexpr std::size_t kernel_index(FsrKernel k) noexcept { return static_cast<std::size_t>(k); }

std::vector<std::string> kernel_defines(const KernelInfo& k, const r::Capabilities& caps) {
    std::vector<std::string> d;
    if (k.sharpen) d.emplace_back(kSharpenDefine);
    if (caps.device_scope_atomics && k.entry == "csPrepareInputs") d.emplace_back(kDeviceScopeDefine);
    return d;
}

bool has_binding(const Renderer::Shader& s, std::string_view name) {
    return std::any_of(s.bindings.begin(), s.bindings.end(), [name](const r::ShaderBinding& b) { return b.name == name; });
}

// The formats FSR stores and samples, with the usage each needs.
struct FormatNeed { r::Format format; std::uint32_t usage; std::string_view name; };
constexpr std::array<FormatNeed, 6> kFormats = {{
    {r::Format::R8Unorm, r::TextureUsage::Sampled | r::TextureUsage::Storage | r::TextureUsage::StorageRead, "R8Unorm"},
    {r::Format::R16Float, r::TextureUsage::Sampled | r::TextureUsage::Storage, "R16Float"},
    {r::Format::RG16Float, r::TextureUsage::Sampled | r::TextureUsage::Storage, "RG16Float"},
    {r::Format::R32Float, r::TextureUsage::Sampled | r::TextureUsage::Storage, "R32Float"},
    {r::Format::RGBA8Unorm, r::TextureUsage::Sampled | r::TextureUsage::Storage, "RGBA8Unorm"},
    {r::Format::RGBA16Float, r::TextureUsage::Sampled | r::TextureUsage::Storage, "RGBA16Float"},
}};

// fsr3_callbacks.slang's Fsr3Push: bindless indices, the sampler, the pyramid's and the sharpening's values.
struct FsrPush {
    std::uint32_t color = 0, depth = 0, motion = 0, dilated_depth = 0;
    std::uint32_t dilated_motion = 0, current_luma = 0, previous_luma = 0, farthest_depth = 0;
    std::uint32_t farthest_mip1 = 0, spd_mips = 0, shading_change = 0, accumulation = 0;
    std::uint32_t reactive_masks = 0, luma_history = 0, luma_instability = 0, history = 0;
    std::uint32_t rcas_input = 0, linear_sampler = 0, spd_mip_count = 0, spd_work_groups = 0;
    std::uint32_t spd_offset_x = 0, spd_offset_y = 0, mip5_width = 0, mip5_height = 0;
    std::uint32_t rcas[4] = {0, 0, 0, 0};
};
static_assert(sizeof(FsrPush) == 112, "FsrPush mirrors Fsr3Push");

struct ClearPush {
    std::uint32_t pattern[4] = {0, 0, 0, 0};
    std::uint32_t width = 0, height = 0, words = 0, pad = 0;
};

// One storage resource a pass binds by its parameter name, a texture at one mip or a whole buffer.
struct FsrBind {
    std::string_view slot;
    r::BindingKind kind = r::BindingKind::StorageTexture;
    rg::ResourceId id;
    std::uint32_t mip = 0;
};
using PushField = std::uint32_t FsrPush::*;

struct FsrPass {
    std::string_view name, zone;
    FsrKernel kernel = FsrKernel::PrepareInputs;
    std::vector<rg::ResourceUse> reads, writes;
    std::vector<FsrBind> binds;
    std::vector<std::pair<PushField, rg::TextureId>> indices;  // push fields that take a read texture's bindless index
    FsrPush push;
    std::uint32_t groups_x = 1, groups_y = 1;
};

// One clear of FSR's: a texture to zero, or a buffer's words to a repeated pattern.
struct FsrClear {
    FsrKernel kernel = FsrKernel::ClearWords;
    rg::ResourceId id;
    std::uint32_t width = 0, height = 0, words = 0;
    std::uint32_t pattern[4] = {0, 0, 0, 0};
};

std::uint32_t float_bits(float v) noexcept {
    std::uint32_t u = 0;
    std::memcpy(&u, &v, sizeof u);
    return u;
}

// FidelityFX's CPU half conversion: truncating, with overflow and infinity at the largest finite half.
std::uint32_t half_bits(float v) noexcept {
    const std::uint32_t u = float_bits(v);
    const std::uint32_t i = u >> 23;
    const std::uint32_t sign = (i & 0x100u) != 0 ? 0x8000u : 0u;
    const int e = static_cast<int>(i & 0xFFu) - 127;
    std::uint32_t base = 0, shift = 24;
    if (e < -24) { base = 0; shift = 24; }
    else if (e < -14) { base = 0x0400u >> static_cast<std::uint32_t>(-e - 14); shift = static_cast<std::uint32_t>(-e - 1); }
    else if (e <= 15) { base = static_cast<std::uint32_t>(e + 15) << 10; shift = 13; }
    else { base = 0x7BFFu; shift = 24; }
    return (sign | base) + ((u & 0x7FFFFFu) >> shift);
}

// FSR's RCAS constants for a sharpness of 0..1, remapped to stops as FSR 3.1 does.
void rcas_constants(float sharpness, std::uint32_t (&con)[4]) noexcept {
    const float stops = -2.0f * sharpness + 2.0f;
    const float linear = std::exp2(-stops);
    con[0] = float_bits(linear);
    con[1] = half_bits(linear) + (half_bits(linear) << 16);
    con[2] = 0;
    con[3] = 0;
}

std::uint32_t ceil_div(std::uint32_t a, std::uint32_t b) noexcept { return (a + b - 1) / b; }
std::uint32_t half_size(std::uint32_t v) noexcept { return std::max(1u, v / 2); }

std::uint32_t level_count(std::uint32_t w, std::uint32_t h) noexcept {
    std::uint32_t n = 1;
    for (std::uint32_t m = std::max(w, h); m > 1; m >>= 1) ++n;
    return n;
}

std::uint64_t texture_bytes(std::uint32_t w, std::uint32_t h, r::Format f) noexcept {
    return static_cast<std::uint64_t>(w) * h * r::format_bytes_per_block(f);
}

// Templates, so these helpers never name the renderer's private UpscalerFsr.
template <class Fsr>
void destroy_resources(Fsr& f, r::Device& device) noexcept {
    for (int i = 0; i < 2; ++i)
        for (r::TextureHandle* t : {&f.accumulation[i], &f.luma[i], &f.luma_history[i], &f.upscaled[i]})
            if (t->valid()) { device.destroy(*t); *t = r::TextureHandle{}; }
    if (f.new_locks.valid()) { device.destroy(f.new_locks); f.new_locks = r::TextureHandle{}; }
    if (f.frame_info.valid()) { device.destroy(f.frame_info); f.frame_info = r::BufferHandle{}; }
    f.render_width = f.render_height = f.display_width = f.display_height = 0;
    f.bytes = 0;
}

// FSR keeps these resources across frames of the same size.
template <class Fsr>
bool ensure_resources(Fsr& f, r::Device& device, std::uint32_t rw, std::uint32_t rh, std::uint32_t dw, std::uint32_t dh) {
    if (f.new_locks.valid() && f.render_width == rw && f.render_height == rh && f.display_width == dw && f.display_height == dh) return true;
    destroy_resources(f, device);
    const auto make = [&device, &f](std::uint32_t w, std::uint32_t h, r::Format format, std::uint32_t extra, std::string_view name) {
        r::TextureDesc td;
        td.width = w; td.height = h;
        td.format = format;
        td.usage = r::TextureUsage::Sampled | r::TextureUsage::Storage | r::TextureUsage::Bindless | extra;
        td.name = name;
        f.bytes += texture_bytes(w, h, format);
        return device.create_texture(td);
    };
    f.accumulation[0] = make(rw, rh, r::Format::R8Unorm, 0, "fsr-accumulation-1");
    f.accumulation[1] = make(rw, rh, r::Format::R8Unorm, 0, "fsr-accumulation-2");
    f.luma[0] = make(rw, rh, r::Format::R16Float, 0, "fsr-luma-1");
    f.luma[1] = make(rw, rh, r::Format::R16Float, 0, "fsr-luma-2");
    f.luma_history[0] = make(rw, rh, r::Format::RGBA16Float, 0, "fsr-luma-history-1");
    f.luma_history[1] = make(rw, rh, r::Format::RGBA16Float, 0, "fsr-luma-history-2");
    f.upscaled[0] = make(dw, dh, r::Format::RGBA16Float, 0, "fsr-upscaled-1");
    f.upscaled[1] = make(dw, dh, r::Format::RGBA16Float, 0, "fsr-upscaled-2");
    f.new_locks = make(dw, dh, r::Format::R8Unorm, r::TextureUsage::StorageRead, "fsr-new-locks");
    r::BufferDesc bd;
    bd.usage = r::BufferUsage::Storage;
    bd.size = 16; bd.name = "fsr-frame-info";
    f.frame_info = device.create_buffer(bd);
    f.bytes += 16;
    for (int i = 0; i < 2; ++i) f.accumulation_state[i] = f.luma_state[i] = f.luma_history_state[i] = f.upscaled_state[i] = r::ResourceState::Undefined;
    f.new_locks_state = f.frame_info_state = r::ResourceState::Undefined;
    bool ok = f.new_locks.valid() && f.frame_info.valid();
    for (int i = 0; i < 2; ++i) ok = ok && f.accumulation[i].valid() && f.luma[i].valid() && f.luma_history[i].valid() && f.upscaled[i].valid();
    if (!ok) {
        destroy_resources(f, device);
        return false;
    }
    f.render_width = rw; f.render_height = rh; f.display_width = dw; f.display_height = dh;
    f.first = true;
    f.constants = FsrConstants{};
    return true;
}

std::string format_refusal(const r::Device& device) {
    for (const FormatNeed& n : kFormats)
        if (!device.supports_format(n.format, n.usage))
            return "FSR needs " + std::string(n.name) + ((n.usage & r::TextureUsage::StorageRead) != 0 ? " as a storage texture it reads and writes" : " as a storage texture it samples") + ", this device lacks it";
    return {};
}
}  // namespace

std::string Renderer::fsr_refusal() const {
    std::string why = format_refusal(device_);
    if (!why.empty() || !fsr_ || !fsr_->build.done()) return why;
    if (!fsr_->ok) return fsr_->error.empty() ? std::string("FSR's kernels did not build") : fsr_->error;
    return fsr_->error;
}

bool Renderer::fsr_pipelines() {
    if (!fsr_) fsr_ = std::make_unique<UpscalerFsr>();
    UpscalerFsr& f = *fsr_;
    if (f.build.done()) return f.ok;
    const bool ready = f.build.ready(device_, [this] {
        UpscalerFsr& u = *fsr_;
        for (std::size_t k = 0; k < kFsrKernels; ++k) {
            const KernelInfo& info = kKernels[k];
            std::string err;
            if (!build_shader(device_, info.file, info.entry, r::ShaderStage::Compute, kernel_defines(info, device_.capabilities()), kDisabledWarnings, u.kernels[k], err)) {
                u.error = "FSR's kernel " + std::string(info.entry) + (info.sharpen ? " (sharpening)" : "") + " did not build: " + err;
                core::emit(core::Severity::Error, "renderer", u.error);
                return;
            }
            for (const std::string_view slot : info.slots)
                if (!slot.empty() && !has_binding(u.kernels[k], slot)) {
                    u.error = "FSR's kernel " + std::string(info.entry) + " has no parameter " + std::string(slot);
                    core::emit(core::Severity::Error, "renderer", u.error);
                    return;
                }
            r::ComputePipelineDesc cd;
            cd.compute = u.kernels[k].object.get();
            cd.name = "renderer-fsr";
            u.pipelines[k] = device_.create_compute_pipeline(cd);
            if (!u.pipelines[k].valid()) {
                u.error = "FSR's pipeline " + std::string(info.entry) + " did not build";
                core::emit(core::Severity::Error, "renderer", u.error);
                return;
            }
        }
        u.ok = true;
    });
    if (!ready) {
        if (!capturing_ && !census_running_) return false;
        f.build.wait();
    }
    return f.ok;
}

std::vector<shaders::CompileRequest> upscaler_census(r::Device& device) {
    std::vector<shaders::CompileRequest> out;
    const auto& caps = device.capabilities();
    const std::source_location where = std::source_location::current();
    if (upscaler_refusal(caps, UpscalerBackend::Fsr).empty()) {
        for (const KernelInfo& info : kKernels)
            out.push_back(shader_request(device, info.file, info.entry, r::ShaderStage::Compute, kernel_defines(info, caps), kDisabledWarnings, where));
    }
    if (upscaler_refusal(caps, UpscalerBackend::Xess).empty()) {
        for (const char* entry : {"csMain", "csFallback"})
            out.push_back(shader_request(device, "upscaler_xess_inputs.slang", entry, r::ShaderStage::Compute, {}, {}, where));
    }
    return out;
}

std::uint64_t Renderer::fsr_bytes() const noexcept { return fsr_ ? fsr_->bytes : 0u; }

void Renderer::fsr_release() noexcept {
    if (!fsr_) return;
    fsr_->build.reset();
    destroy_resources(*fsr_, device_);
    for (r::PipelineHandle& p : fsr_->pipelines)
        if (p.valid()) device_.destroy(p);
    fsr_.reset();
}

rg::TextureId Renderer::add_fsr(rg::Graph& graph, const FsrInputs& in) {
    if (!fsr_ || !fsr_->build.done() || !fsr_->ok || !format_refusal(device_).empty()) return {};
    if (!in.color.valid() || !in.depth.valid() || !in.motion.valid()) return {};
    const std::uint32_t rw = in.render_width, rh = in.render_height, dw = in.display_width, dh = in.display_height;
    if (rw == 0 || rh == 0 || dw == 0 || dh == 0) return {};
    UpscalerFsr& f = *fsr_;
    if (!ensure_resources(f, device_, rw, rh, dw, dh)) {
        f.error = "FSR could not make its textures at " + std::to_string(rw) + "x" + std::to_string(rh) + " to " + std::to_string(dw) + "x" + std::to_string(dh);
        core::emit(core::Severity::Error, "renderer", f.error);
        return {};
    }
    f.error.clear();
    const bool first = f.first;
    const bool reset = in.reset || first;
    f.first = false;
    const bool odd = (f.resource_frame & 1u) != 0;
    const std::uint32_t read = odd ? 1u : 0u, write = odd ? 0u : 1u;
    const bool sharpen = in.sharpness > 0.0f;

    FsrConstants& c = f.constants;
    c.previous_jitter[0] = c.jitter[0]; c.previous_jitter[1] = c.jitter[1];
    c.jitter[0] = in.jitter[0]; c.jitter[1] = in.jitter[1];
    c.previous_render_size[0] = c.render_size[0]; c.previous_render_size[1] = c.render_size[1];
    c.render_size[0] = static_cast<std::int32_t>(rw); c.render_size[1] = static_cast<std::int32_t>(rh);
    c.max_render_size[0] = c.render_size[0]; c.max_render_size[1] = c.render_size[1];
    c.tan_half_fov = in.tan_half_fov_y * in.aspect;
    c.view_space_to_meters = 1.0f;
    const float near_plane = std::min(in.near_plane, in.far_plane), far_plane = std::max(in.near_plane, in.far_plane);
    const float q = far_plane / (near_plane - far_plane);
    c.device_to_view_depth[0] = -q;
    c.device_to_view_depth[1] = q * near_plane;
    c.device_to_view_depth[2] = in.tan_half_fov_y * in.aspect;
    c.device_to_view_depth[3] = in.tan_half_fov_y;
    c.previous_upscale_size[0] = c.upscale_size[0]; c.previous_upscale_size[1] = c.upscale_size[1];
    c.upscale_size[0] = static_cast<std::int32_t>(dw); c.upscale_size[1] = static_cast<std::int32_t>(dh);
    c.max_upscale_size[0] = c.upscale_size[0]; c.max_upscale_size[1] = c.upscale_size[1];
    c.downscale_factor[0] = static_cast<float>(rw) / static_cast<float>(dw);
    c.downscale_factor[1] = static_cast<float>(rh) / static_cast<float>(dh);
    c.delta_pre_exposure = in.delta_pre_exposure > 0.0f ? in.delta_pre_exposure : 1.0f;
    // FSR expects the reverse of the renderer's UV motion.
    c.motion_vector_scale[0] = -static_cast<float>(rw) / static_cast<float>(rw);
    c.motion_vector_scale[1] = -static_cast<float>(rh) / static_cast<float>(rh);
    c.motion_vector_jitter_cancellation[0] = c.motion_vector_jitter_cancellation[1] = 0.0f;
    const float phases = std::max(1.0f, in.jitter_phases);
    if (reset || c.jitter_sequence_length == 0.0f) c.jitter_sequence_length = phases;
    else {
        const std::int32_t delta = static_cast<std::int32_t>(phases - c.jitter_sequence_length);
        if (delta > 0) c.jitter_sequence_length += 1.0f;
        else if (delta < 0) c.jitter_sequence_length -= 1.0f;
    }
    c.delta_time = std::clamp(in.delta_time, 0.0f, 1.0f);
    c.frame_index = reset ? 0.0f : c.frame_index + 1.0f;
    const rg::BufferId constants = frame_constants(graph, std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t*>(&c), sizeof c), "fsr-constants");

    const std::uint32_t hw = half_size(rw), hh = half_size(rh);
    const std::uint32_t spd_x = (rw - 1) / kSpdTile + 1, spd_y = (rh - 1) / kSpdTile + 1;
    const std::uint32_t spd_mips = std::min(static_cast<std::uint32_t>(std::bit_width(std::max(rw, rh)) - 1), 12u);
    const std::uint32_t mip5_w = std::max(1u, hw >> 5), mip5_h = std::max(1u, hh >> 5);
    const std::uint32_t change_mips = std::min(kShadingChangeMips, level_count(hw, hh));
    const std::uint32_t linear_sampler = sampler_index(true, false);

    const auto transient = [&graph](std::uint32_t w, std::uint32_t h, r::Format format, std::uint32_t mips, std::uint32_t extra, std::string_view name) {
        r::TextureDesc td;
        td.width = w; td.height = h; td.mips = mips;
        td.format = format;
        td.usage = r::TextureUsage::Sampled | r::TextureUsage::Storage | r::TextureUsage::Bindless | extra;
        td.name = name;
        return graph.create_texture(td);
    };
    const rg::TextureId dilated_depth = transient(rw, rh, r::Format::R32Float, 1, 0, "fsr-dilated-depth");
    const rg::TextureId dilated_motion = transient(rw, rh, r::Format::RG16Float, 1, 0, "fsr-dilated-motion");
    const rg::TextureId farthest_depth = transient(rw, rh, r::Format::R16Float, 1, 0, "fsr-farthest-depth");
    const rg::TextureId luma_instability = transient(rw, rh, r::Format::R16Float, 1, 0, "fsr-luma-instability");
    const rg::TextureId farthest_mip1 = transient(hw, hh, r::Format::R16Float, 1, 0, "fsr-farthest-depth-mip1");
    const rg::TextureId change_pyramid = transient(hw, hh, r::Format::RG16Float, change_mips, 0, "fsr-spd-mips");
    const rg::TextureId shading_change = transient(hw, hh, r::Format::R8Unorm, 1, 0, "fsr-shading-change");
    const rg::TextureId reactive_masks = transient(rw, rh, r::Format::RGBA8Unorm, 1, 0, "fsr-dilated-reactive-masks");
    const rg::TextureId output = transient(dw, dh, r::Format::RGBA16Float, 1, r::TextureUsage::CopySource, "fsr-output");
    r::BufferDesc bd;
    bd.usage = r::BufferUsage::Storage;
    bd.size = static_cast<std::uint64_t>(rw) * rh * 4; bd.name = "fsr-reconstructed-depth";
    const rg::BufferId reconstructed = graph.create_buffer(bd);
    bd.size = static_cast<std::uint64_t>(mip5_w) * mip5_h * 8; bd.name = "fsr-luma-mip5";
    const rg::BufferId mip5 = graph.create_buffer(bd);

    static constexpr std::string_view kAccumulationNames[2] = {"fsr-accumulation-1", "fsr-accumulation-2"};
    static constexpr std::string_view kLumaNames[2] = {"fsr-luma-1", "fsr-luma-2"};
    static constexpr std::string_view kHistoryNames[2] = {"fsr-luma-history-1", "fsr-luma-history-2"};
    static constexpr std::string_view kUpscaledNames[2] = {"fsr-upscaled-1", "fsr-upscaled-2"};
    rg::TextureId accumulation[2], luma[2], luma_history[2], upscaled[2];
    for (std::uint32_t i = 0; i < 2; ++i) {
        accumulation[i] = graph.import_texture(f.accumulation[i], f.accumulation_state[i], kAccumulationNames[i]);
        luma[i] = graph.import_texture(f.luma[i], f.luma_state[i], kLumaNames[i]);
        luma_history[i] = graph.import_texture(f.luma_history[i], f.luma_history_state[i], kHistoryNames[i]);
        upscaled[i] = graph.import_texture(f.upscaled[i], f.upscaled_state[i], kUpscaledNames[i]);
    }
    const rg::TextureId new_locks = graph.import_texture(f.new_locks, f.new_locks_state, "fsr-new-locks");
    const rg::BufferId frame_info = graph.import_buffer(f.frame_info, f.frame_info_state, "fsr-frame-info");

    const UpscalerFsr* fsr = fsr_.get();
    {
        std::vector<FsrClear> clears;
        const auto clear_texture = [&clears](FsrKernel k, rg::TextureId id, std::uint32_t w, std::uint32_t h) {
            FsrClear cl;
            cl.kernel = k; cl.id = id; cl.width = w; cl.height = h;
            clears.push_back(cl);
        };
        const auto clear_words = [&clears](rg::BufferId id, std::uint32_t words, std::uint32_t a, std::uint32_t b, std::uint32_t cc, std::uint32_t d) {
            FsrClear cl;
            cl.kernel = FsrKernel::ClearWords; cl.id = id; cl.words = words;
            cl.pattern[0] = a; cl.pattern[1] = b; cl.pattern[2] = cc; cl.pattern[3] = d;
            const std::uint32_t groups = ceil_div(words, kClearRow);
            const std::uint32_t row_groups = std::min(groups, 1024u);
            cl.width = row_groups * kClearRow;
            cl.height = ceil_div(groups, row_groups);
            clears.push_back(cl);
        };
        if (first) {
            for (std::uint32_t i = 0; i < 2; ++i) clear_texture(FsrKernel::ClearR8, accumulation[i], rw, rh);
            for (std::uint32_t i = 0; i < 2; ++i) clear_texture(FsrKernel::ClearR16F, luma[i], rw, rh);
        }
        if (reset) {
            if (!first) clear_texture(FsrKernel::ClearR8, accumulation[read], rw, rh);
            clear_words(frame_info, 4, float_bits(-1.0f), float_bits(1.0f), 0, 0);
        }
        const std::uint32_t far_bits = float_bits(1.0f);
        clear_words(reconstructed, rw * rh, far_bits, far_bits, far_bits, far_bits);
        post_pass_names_.emplace_back("fsr-clear");
        rg::PassDesc p;
        p.name = post_pass_names_.back();
        p.queue = r::QueueType::Graphics;
        for (const FsrClear& cl : clears) p.writes.push_back(rg::ResourceUse{cl.id, rg::Access::ShaderWrite});
        p.execute = [fsr, clears = std::move(clears)](rg::PassContext& ctx) {
            JAGE_PROFILE_ZONE("renderer.fsr_clear", "renderer");
            for (const FsrClear& cl : clears) {
                const std::size_t k = kernel_index(cl.kernel);
                ctx.list.set_pipeline(fsr->pipelines[k]);
                const std::uint32_t slot = fsr->kernels[k].slot(kKernels[k].slots[0]);
                ClearPush push;
                std::memcpy(push.pattern, cl.pattern, sizeof push.pattern);
                push.width = cl.width; push.height = cl.height; push.words = cl.words;
                if (cl.kernel == FsrKernel::ClearWords) {
                    ctx.list.set_parameter_buffer(r::BindingKind::StorageBuffer, slot, ctx.buffer(cl.id), 0);
                    ctx.list.push_constants(std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t*>(&push), sizeof push));
                    ctx.list.dispatch(cl.width / kClearRow, cl.height, 1);
                } else {
                    ctx.list.set_parameter_texture(r::BindingKind::StorageTexture, slot, ctx.texture(cl.id), r::TextureRange{0, 1, 0, 1});
                    ctx.list.push_constants(std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t*>(&push), sizeof push));
                    ctx.list.dispatch(ceil_div(cl.width, kGroup), ceil_div(cl.height, kGroup), 1);
                }
            }
        };
        (void)graph.add_pass(std::move(p));
    }

    const auto add = [this, &graph, fsr, constants, linear_sampler](FsrPass pass) {
        post_pass_names_.emplace_back(pass.name);
        rg::PassDesc p;
        p.name = post_pass_names_.back();
        p.queue = r::QueueType::Graphics;
        p.reads = pass.reads;
        p.reads.push_back(rg::ResourceUse{constants, rg::Access::ShaderRead});
        p.writes = pass.writes;
        pass.push.linear_sampler = linear_sampler;
        p.execute = [this, fsr, constants, s = std::move(pass)](rg::PassContext& ctx) {
            JAGE_PROFILE_ZONE(s.zone, "renderer");
            const std::size_t k = kernel_index(s.kernel);
            const Shader& kernel = fsr->kernels[k];
            ctx.list.set_pipeline(fsr->pipelines[k]);
            if (has_binding(kernel, "gFsr")) ctx.list.set_parameter_buffer(r::BindingKind::ConstantBuffer, kernel.slot("gFsr"), ctx.buffer(constants), 0);
            for (const FsrBind& b : s.binds) {
                if (!has_binding(kernel, b.slot)) continue;
                if (b.kind == r::BindingKind::StorageTexture) ctx.list.set_parameter_texture(b.kind, kernel.slot(b.slot), ctx.texture(b.id), r::TextureRange{b.mip, 1, 0, 1});
                else ctx.list.set_parameter_buffer(b.kind, kernel.slot(b.slot), ctx.buffer(b.id), 0);
            }
            FsrPush push = s.push;
            for (const auto& [field, id] : s.indices) push.*field = device_.bindless_index(ctx.texture(id));
            ctx.list.push_constants(std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t*>(&push), sizeof push));
            ctx.list.dispatch(s.groups_x, s.groups_y, 1);
        };
        (void)graph.add_pass(std::move(p));
    };
    const auto rd = [](rg::ResourceId id) { return rg::ResourceUse{id, rg::Access::ShaderRead}; };
    const auto wr = [](rg::ResourceId id) { return rg::ResourceUse{id, rg::Access::ShaderWrite}; };
    const r::BindingKind tex = r::BindingKind::StorageTexture, buf = r::BindingKind::StorageBuffer;
    const std::uint32_t src_x = ceil_div(rw, kGroup), src_y = ceil_div(rh, kGroup);

    {
        FsrPass s;
        s.name = "fsr-prepare-inputs"; s.zone = "renderer.fsr_prepare_inputs"; s.kernel = FsrKernel::PrepareInputs;
        s.reads = {rd(in.color), rd(in.depth), rd(in.motion)};
        s.writes = {wr(reconstructed), wr(dilated_motion), wr(dilated_depth), wr(farthest_depth), wr(luma[read])};
        s.binds = {{"gReconstructedDepthOut", buf, reconstructed}, {"gDilatedMotionOut", tex, dilated_motion}, {"gDilatedDepthOut", tex, dilated_depth},
                   {"gFarthestDepthOut", tex, farthest_depth}, {"gCurrentLumaOut", tex, luma[read]}};
        s.indices = {{&FsrPush::color, in.color}, {&FsrPush::depth, in.depth}, {&FsrPush::motion, in.motion}};
        s.groups_x = src_x; s.groups_y = src_y;
        add(std::move(s));
    }
    {
        FsrPass s;
        s.name = "fsr-luma-pyramid"; s.zone = "renderer.fsr_luma_pyramid"; s.kernel = FsrKernel::LumaPyramid;
        s.reads = {rd(luma[read]), rd(farthest_depth)};
        s.writes = {wr(frame_info), wr(mip5), wr(farthest_mip1)};
        s.binds = {{"gFrameInfo", buf, frame_info}, {"gLumaMip5", buf, mip5}, {"gFarthestMip1Out", tex, farthest_mip1}};
        s.indices = {{&FsrPush::current_luma, luma[read]}, {&FsrPush::farthest_depth, farthest_depth}};
        s.push.spd_mip_count = spd_mips; s.push.spd_work_groups = spd_x * spd_y;
        s.push.mip5_width = mip5_w; s.push.mip5_height = mip5_h;
        s.groups_x = spd_x; s.groups_y = spd_y;
        if (spd_mips > 6) {
            FsrPass tail = s;
            tail.name = "fsr-luma-pyramid-tail"; tail.zone = "renderer.fsr_luma_pyramid_tail"; tail.kernel = FsrKernel::LumaPyramidTail;
            tail.reads = {};
            tail.writes = {wr(frame_info), wr(mip5), wr(farthest_mip1)};
            tail.binds = {{"gFrameInfo", buf, frame_info}, {"gLumaMip5", buf, mip5}, {"gFarthestMip1Out", tex, farthest_mip1}};
            tail.groups_x = tail.groups_y = 1;
            add(std::move(s));
            add(std::move(tail));
        } else {
            add(std::move(s));
        }
    }
    {
        FsrPass s;
        s.name = "fsr-shading-change-pyramid"; s.zone = "renderer.fsr_shading_change_pyramid"; s.kernel = FsrKernel::ShadingChangePyramid;
        s.reads = {rd(luma[read]), rd(luma[write]), rd(dilated_motion)};
        s.writes = {wr(change_pyramid)};
        s.binds = {{"gSpdMip0", tex, change_pyramid, 0}, {"gSpdMip1", tex, change_pyramid, std::min(1u, change_mips - 1)}, {"gSpdMip2", tex, change_pyramid, std::min(2u, change_mips - 1)}};
        s.indices = {{&FsrPush::current_luma, luma[read]}, {&FsrPush::previous_luma, luma[write]}, {&FsrPush::dilated_motion, dilated_motion}};
        s.push.spd_mip_count = change_mips; s.push.spd_work_groups = spd_x * spd_y;
        s.groups_x = spd_x; s.groups_y = spd_y;
        add(std::move(s));
    }
    {
        FsrPass s;
        s.name = "fsr-shading-change"; s.zone = "renderer.fsr_shading_change"; s.kernel = FsrKernel::ShadingChange;
        s.reads = {rd(change_pyramid)};
        s.writes = {wr(shading_change)};
        s.binds = {{"gShadingChangeOut", tex, shading_change}};
        s.indices = {{&FsrPush::spd_mips, change_pyramid}};
        s.groups_x = ceil_div(rw / 2, kGroup); s.groups_y = ceil_div(rh / 2, kGroup);
        add(std::move(s));
    }
    {
        FsrPass s;
        s.name = "fsr-prepare-reactivity"; s.zone = "renderer.fsr_prepare_reactivity"; s.kernel = FsrKernel::PrepareReactivity;
        s.reads = {rd(reconstructed), rd(dilated_motion), rd(dilated_depth), rd(in.motion), rd(accumulation[read]), rd(shading_change), rd(luma[read])};
        s.writes = {wr(reactive_masks), wr(new_locks), wr(accumulation[write])};
        s.binds = {{"gReconstructedDepth", buf, reconstructed}, {"gReactiveMasksOut", tex, reactive_masks}, {"gNewLocks", tex, new_locks}, {"gAccumulationOut", tex, accumulation[write]}};
        s.indices = {{&FsrPush::dilated_motion, dilated_motion}, {&FsrPush::dilated_depth, dilated_depth}, {&FsrPush::motion, in.motion},
                     {&FsrPush::accumulation, accumulation[read]}, {&FsrPush::shading_change, shading_change}, {&FsrPush::current_luma, luma[read]}};
        s.groups_x = src_x; s.groups_y = src_y;
        add(std::move(s));
    }
    {
        FsrPass s;
        s.name = "fsr-luma-instability"; s.zone = "renderer.fsr_luma_instability"; s.kernel = FsrKernel::LumaInstability;
        s.reads = {rd(reactive_masks), rd(dilated_motion), rd(frame_info), rd(luma_history[read]), rd(farthest_mip1), rd(luma[read])};
        s.writes = {wr(luma_history[write]), wr(luma_instability)};
        s.binds = {{"gFrameInfoIn", buf, frame_info}, {"gLumaHistoryOut", tex, luma_history[write]}, {"gLumaInstabilityOut", tex, luma_instability}};
        s.indices = {{&FsrPush::reactive_masks, reactive_masks}, {&FsrPush::dilated_motion, dilated_motion}, {&FsrPush::luma_history, luma_history[read]},
                     {&FsrPush::farthest_mip1, farthest_mip1}, {&FsrPush::current_luma, luma[read]}};
        s.groups_x = src_x; s.groups_y = src_y;
        add(std::move(s));
    }
    {
        FsrPass s;
        s.name = "fsr-accumulate"; s.zone = "renderer.fsr_accumulate"; s.kernel = sharpen ? FsrKernel::AccumulateSharpen : FsrKernel::Accumulate;
        s.reads = {rd(reactive_masks), rd(dilated_motion), rd(upscaled[read]), rd(farthest_mip1), rd(luma[read]), rd(luma_instability), rd(in.color)};
        s.writes = {wr(upscaled[write]), wr(new_locks)};
        s.binds = {{"gHistoryOut", tex, upscaled[write]}, {"gNewLocks", tex, new_locks}};
        if (!sharpen) {
            s.writes.push_back(wr(output));
            s.binds.push_back({"gUpscaledOut", tex, output});
        }
        s.indices = {{&FsrPush::reactive_masks, reactive_masks}, {&FsrPush::dilated_motion, dilated_motion}, {&FsrPush::history, upscaled[read]},
                     {&FsrPush::farthest_mip1, farthest_mip1}, {&FsrPush::current_luma, luma[read]}, {&FsrPush::luma_instability, luma_instability}, {&FsrPush::color, in.color}};
        s.groups_x = ceil_div(dw, kGroup); s.groups_y = ceil_div(dh, kGroup);
        add(std::move(s));
    }
    if (sharpen) {
        FsrPass s;
        s.name = "fsr-rcas"; s.zone = "renderer.fsr_rcas"; s.kernel = FsrKernel::Rcas;
        s.reads = {rd(upscaled[write])};
        s.writes = {wr(output)};
        s.binds = {{"gUpscaledOut", tex, output}};
        s.indices = {{&FsrPush::rcas_input, upscaled[write]}};
        rcas_constants(std::clamp(in.sharpness, 0.0f, 1.0f), s.push.rcas);
        s.groups_x = ceil_div(dw, kRcasGroup); s.groups_y = ceil_div(dh, kRcasGroup);
        add(std::move(s));
    }

    for (std::uint32_t i = 0; i < 2; ++i) {
        for (const rg::TextureId t : {accumulation[i], luma[i], luma_history[i], upscaled[i]}) graph.export_resource(t, r::ResourceState::ShaderRead);
        f.accumulation_state[i] = f.luma_state[i] = f.luma_history_state[i] = f.upscaled_state[i] = r::ResourceState::ShaderRead;
    }
    graph.export_resource(new_locks, r::ResourceState::ShaderRead);
    graph.export_resource(frame_info, r::ResourceState::ShaderRead);
    f.new_locks_state = f.frame_info_state = r::ResourceState::ShaderRead;
    f.resource_frame = (f.resource_frame + 1) % kResourceFrames;
    return output;
}

}  // namespace jage::renderer
