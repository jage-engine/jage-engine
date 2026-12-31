// source: own, manual 15 "Upscalers"

// Select one temporal resolve and record it at the frame camera's scale.
#include <algorithm>
#include <cmath>
#include <cstring>
#include <utility>

#include "jage/core/diagnostics.hpp"
#include "jage/core/profiler.hpp"
#include "jage/renderer/renderer.hpp"
#include "shader_internal.hpp"
#include "upscaler_internal.hpp"

namespace jage::renderer {

namespace r = jage::rhi;
namespace rg = jage::rendergraph;

namespace {
constexpr std::string_view kXessInputsShader = "upscaler_xess_inputs.slang";
constexpr std::uint32_t kGroup = 8;

// FSR's and XeSS's non-inverted device depth from linear view depth: c + e / view
void device_depth_factors(float near_plane, float far_plane, float& c, float& e) noexcept {
    const float range = std::max(far_plane - near_plane, 1e-6f);
    c = far_plane / range;
    e = -far_plane * near_plane / range;
}
}  // namespace

UpscalerBackend Renderer::screen_upscaler(const RenderSettings& settings, const Camera& camera, std::string& reason) const {
    UpscalerBackend b = settings.upscaler;
    const r::Capabilities& caps = device_.capabilities();
    if (camera.orthographic) { reason = "an orthographic camera needs no perspective reconstruction"; b = UpscalerBackend::None; }
    else if (camera.target_texture.id != 0) { reason = "a render texture camera has no screen resolve"; b = UpscalerBackend::None; }
    else if (!jitter_allowed(settings)) { reason = "the exposure view or a debug view without jitter is on"; b = UpscalerBackend::None; }
    else if (!scene_hdr_active(settings)) { reason = "the frame has no HDR scene target"; b = UpscalerBackend::None; }
    else if (!temporal_capable(caps)) { reason = "the device lacks independent blending for the motion targets"; b = UpscalerBackend::None; }
    while (b != UpscalerBackend::None) {
        std::string why = upscaler_refusal(caps, b);
        if (why.empty() && b == UpscalerBackend::Fsr) why = fsr_refusal();
        if (why.empty() && b == UpscalerBackend::Xess && xess_inputs_ && xess_inputs_->build.done() && !xess_inputs_->ok) why = "XeSS's input kernel did not build";
        if (why.empty() && b == UpscalerBackend::Xess && xess_inputs_ && xess_inputs_->prepare.done()) why = xess_inputs_->refusal;
        if (why.empty() && b == upscaler_failed_ && settings.upscaler == upscaler_status_.requested) why = upscaler_failure_;
        if (why.empty()) break;
        reason += (reason.empty() ? "" : "; ") + why;
        b = b == UpscalerBackend::Xess ? UpscalerBackend::Fsr : UpscalerBackend::None;
    }
    return b;
}

RenderSettings Renderer::upscaled_settings(const RenderSettings& settings, const Camera& camera) {
    RenderSettings s = settings;
    UpscalerStatus& st = upscaler_status_;
    if (st.requested != settings.upscaler) { upscaler_failed_ = UpscalerBackend::None; upscaler_failure_.clear(); }
    if (xess_execute_failed_.exchange(false) && settings.upscaler == UpscalerBackend::Xess) {
        upscaler_failed_ = UpscalerBackend::Xess;
        upscaler_failure_ = "XeSS failed to record its work on this device";
    }
    st = {};
    st.requested = settings.upscaler;
    st.mode = settings.upscaler_mode;
    std::string reason;
    const UpscalerBackend b = screen_upscaler(settings, camera, reason);
    s.upscaler = b;
    st.reference_scale = b == UpscalerBackend::Fsr && settings.reference_fsr_scale >= 0.5f && settings.reference_fsr_scale <= 1.0f;
    if (b != UpscalerBackend::None) s.render_scale = st.reference_scale ? settings.reference_fsr_scale : upscaler_scale(b, settings.upscaler_mode);
    if (!reason.empty() && reason != upscaler_logged_)
        core::emit(core::Severity::Info, "renderer", "render.upscaler " + std::string(upscaler_name(settings.upscaler)) + ": " + reason + "; " +
                                                         (b == UpscalerBackend::None ? std::string("no upscaler runs") : std::string(upscaler_name(b)) + " runs"));
    upscaler_logged_ = reason;
    st.active = b;
    st.ratio = st.reference_scale ? 1.0f / s.render_scale : upscaler_ratio(b, settings.upscaler_mode);
    st.reason = std::move(reason);
    return s;
}

bool Renderer::upscaler_ready(UpscalerBackend backend) {
    if (backend == UpscalerBackend::Fsr) return fsr_pipelines();
    if (backend != UpscalerBackend::Xess) return false;
    if (!xess_inputs_) xess_inputs_ = std::make_unique<UpscalerXessInputs>();
    UpscalerXessInputs& x = *xess_inputs_;
    if (x.build.done()) return x.ok;
    const bool ready = x.build.ready(device_, [this] {
        UpscalerXessInputs& in = *xess_inputs_;
        std::string err;
        if (!build_shader(device_, kXessInputsShader, "csMain", r::ShaderStage::Compute, in.kernel, err) ||
            !build_shader(device_, kXessInputsShader, "csFallback", r::ShaderStage::Compute, in.fallback, err)) {
            core::emit(core::Severity::Error, "renderer", "XeSS's input kernel did not build: " + err);
            return;
        }
        in.slot_depth = in.kernel.slot("gDeviceDepth"); in.slot_mask = in.kernel.slot("gResponsive");
        r::ComputePipelineDesc cd;
        cd.compute = in.kernel.object.get();
        cd.name = "renderer-xess-inputs";
        in.pipeline = device_.create_compute_pipeline(cd);
        in.slot_output = in.fallback.slot("gFallback");
        cd.compute = in.fallback.object.get();
        cd.name = "renderer-xess-fallback";
        in.fallback_pipeline = device_.create_compute_pipeline(cd);
        if (!in.pipeline.valid() || !in.fallback_pipeline.valid()) { core::emit(core::Severity::Error, "renderer", "XeSS's input pipeline did not build"); return; }
        in.ok = true;
    });
    if (!ready) {
        if (!capturing_ && !census_running_) return false;
        x.build.wait();
    }
    if (!x.ok) { upscaler_failed_ = UpscalerBackend::Xess; upscaler_failure_ = "XeSS's input kernel did not build"; }
    return x.ok;
}

bool Renderer::next_xess_ready(const RenderSettings& settings) {
    UpscalerXessInputs& x = *xess_inputs_;
    const auto w = unscaled_width(settings), h = unscaled_height(settings);
    if (x.prepare.pending()) return false;
    if (x.prepare.done()) {
        if (x.width == w && x.height == h && x.mode == settings.upscaler_mode) return x.refusal.empty();
        x.prepare.reset();
        xess_destroy(std::exchange(x.next, nullptr), false);
    }
    x.width = w;
    x.height = h;
    x.mode = settings.upscaler_mode;
    x.refusal.clear();
    (void)x.prepare.start_on_worker([&x, &dev = device_] {
        const auto rw = upscaler_render_side(x.width, UpscalerBackend::Xess, x.mode);
        const auto rh = upscaler_render_side(x.height, UpscalerBackend::Xess, x.mode);
        (void)xess_prepare(x.next, dev, x.width, x.height, rw, rh, x.mode, x.refusal);
    });
    return false;
}

rg::TextureId Renderer::add_upscaler(rg::Graph& graph, rg::TextureId scene, rg::TextureId velocity, rg::TextureId depth, const RenderSettings& settings) {
    temporal_view_ = rg::TextureId{};
    frame_upscaled_ = false;
    if (frame_upscaler_ == UpscalerBackend::None || !temporal_ || !temporal_->prepared || !velocity.valid() || !depth.valid()) return scene;
    TemporalState& st = *temporal_;
    if (frame_upscaler_ == upscaler_failed_) return scene;
    const bool reset = st.reset;
    rg::TextureId out;
    if (frame_upscaler_ == UpscalerBackend::Fsr) {
        FsrInputs in;
        in.color = scene; in.depth = depth; in.motion = velocity;
        in.render_width = settings.width; in.render_height = settings.height;
        in.display_width = unscaled_width(settings); in.display_height = unscaled_height(settings);
        in.jitter[0] = frame_jitter_.pixels[0]; in.jitter[1] = frame_jitter_.pixels[1];
        in.near_plane = camera_.camera.near_plane; in.far_plane = camera_.camera.far_plane;
        const float cot_y = frame_projection_.m[5];
        in.tan_half_fov_y = cot_y != 0.0f ? 1.0f / cot_y : 1.0f;
        in.aspect = frame_projection_.m[0] != 0.0f ? cot_y / frame_projection_.m[0] : 1.0f;
        in.delta_time = shader_clock_.delta > 0.0 ? static_cast<float>(shader_clock_.delta) : 1.0f / 60.0f;
        in.delta_pre_exposure = st.pre_exposure > 0.0f && !reset ? frame_pre_exposure_ / st.pre_exposure : 1.0f;
        in.jitter_phases = static_cast<float>(std::max(1u, frame_jitter_.phases));
        in.sharpness = std::clamp(settings.aa_sharpness, 0.0f, 1.0f);
        in.reset = reset;
        out = add_fsr(graph, in);
        if (!out.valid()) { upscaler_failed_ = UpscalerBackend::Fsr; upscaler_failure_ = fsr_refusal().empty() ? std::string("FSR could not record its passes") : fsr_refusal(); }
    } else {
        out = add_xess(graph, scene, velocity, depth, settings, reset);
    }
    if (!out.valid()) return scene;
    st.pre_exposure = frame_pre_exposure_;
    st.resolved = true;
    ++st.frames;
    frame_upscaled_ = true;
    ++stats_.post_passes;
    stats_.upscaler = frame_upscaler_;
    UpscalerStatus& us = upscaler_status_;
    us.active = frame_upscaler_;
    us.render_width = settings.width; us.render_height = settings.height;
    us.display_width = unscaled_width(settings); us.display_height = unscaled_height(settings);
    us.reset = reset;
    us.resets = st.resets;
    us.jitter_phases = frame_jitter_.phases;
    us.bytes = frame_upscaler_ == UpscalerBackend::Fsr ? fsr_bytes() : 0u;
    us.calls_elsewhere = frame_upscaler_ == UpscalerBackend::Xess ? xess_calls_elsewhere(xess_) : 0u;
    return out;
}

rg::TextureId Renderer::add_xess(rg::Graph& graph, rg::TextureId scene, rg::TextureId velocity, rg::TextureId depth, const RenderSettings& settings, bool reset) {
    const std::uint32_t rw = settings.width, rh = settings.height, dw = unscaled_width(settings), dh = unscaled_height(settings);
    std::string error;
    if (!xess_inputs_ || !xess_inputs_->ok) return {};
    if (xess_inputs_->prepare.done() && xess_inputs_->next != nullptr) {
        retire_xess();
        xess_ = std::exchange(xess_inputs_->next, nullptr);
        xess_inputs_->prepare.reset();
    }
    if (!xess_prepare(xess_, device_, dw, dh, rw, rh, settings.upscaler_mode, error)) {
        upscaler_failed_ = UpscalerBackend::Xess;
        upscaler_failure_ = error;
        return {};
    }
    r::TextureDesc td;
    td.width = rw; td.height = rh;
    td.usage = r::TextureUsage::Storage | r::TextureUsage::Sampled;
    td.format = r::Format::R32Float; td.name = "xess-depth";
    const rg::TextureId device_depth = graph.create_texture(td);
    td.format = r::Format::R8Unorm; td.name = "xess-responsive";
    const rg::TextureId mask = graph.create_texture(td);
    td.width = dw; td.height = dh;
    td.format = r::Format::RGBA16Float; td.name = "xess-out";
    td.usage = r::TextureUsage::Storage | r::TextureUsage::Sampled | r::TextureUsage::Bindless | r::TextureUsage::CopySource;
    const rg::TextureId out = graph.create_texture(td);
    float c = 1, e = 0;
    device_depth_factors(camera_.camera.near_plane, camera_.camera.far_plane, c, e);
    const UpscalerXessInputs* in = xess_inputs_.get();
    {
        post_pass_names_.emplace_back("xess-inputs");
        rg::PassDesc p;
        p.name = post_pass_names_.back();
        p.queue = r::QueueType::Graphics;
        p.reads = {rg::ResourceUse{depth, rg::Access::ShaderRead}, rg::ResourceUse{velocity, rg::Access::ShaderRead}};
        p.writes = {rg::ResourceUse{device_depth, rg::Access::ShaderWrite}, rg::ResourceUse{mask, rg::Access::ShaderWrite}};
        const float far_plane = camera_.camera.far_plane;
        p.execute = [this, in, depth, velocity, device_depth, mask, rw, rh, c, e, far_plane](rg::PassContext& ctx) {
            JAGE_PROFILE_ZONE("renderer.xess_inputs", "renderer");
            ctx.list.set_pipeline(in->pipeline);
            ctx.list.set_parameter_texture(r::BindingKind::StorageTexture, in->slot_depth, ctx.texture(device_depth), r::TextureRange{});
            ctx.list.set_parameter_texture(r::BindingKind::StorageTexture, in->slot_mask, ctx.texture(mask), r::TextureRange{});
            struct Push { std::uint32_t depth, motion, width, height; float c, e, far_plane, pad; } push{};
            push.depth = device_.bindless_index(ctx.texture(depth)); push.motion = device_.bindless_index(ctx.texture(velocity));
            push.width = rw; push.height = rh; push.c = c; push.e = e; push.far_plane = far_plane;
            ctx.list.push_constants(std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t*>(&push), sizeof push));
            ctx.list.dispatch((rw + kGroup - 1) / kGroup, (rh + kGroup - 1) / kGroup, 1);
        };
        (void)graph.add_pass(std::move(p));
    }
    post_pass_names_.emplace_back("xess");
    rg::PassDesc p;
    p.name = post_pass_names_.back();
    p.queue = r::QueueType::Graphics;
    p.reads = {rg::ResourceUse{scene, rg::Access::ShaderRead}, rg::ResourceUse{device_depth, rg::Access::ShaderRead}, rg::ResourceUse{velocity, rg::Access::ShaderRead}, rg::ResourceUse{mask, rg::Access::ShaderRead}};
    p.writes = {rg::ResourceUse{out, rg::Access::ShaderWrite}};
    p.side_effects = true;
    XessFrame frame_in;
    frame_in.render_width = rw; frame_in.render_height = rh;
    frame_in.jitter[0] = frame_jitter_.pixels[0]; frame_in.jitter[1] = frame_jitter_.pixels[1];
    frame_in.velocity_scale[0] = -static_cast<float>(rw); frame_in.velocity_scale[1] = -static_cast<float>(rh);
    frame_in.reset = reset;
    XessContext* context = xess_;
    const std::uint32_t linear = sampler_index(true, false);
    p.execute = [this, context, frame_in, scene, device_depth, velocity, mask, out, in, linear, dw, dh](rg::PassContext& ctx) {
        JAGE_PROFILE_ZONE("renderer.xess", "renderer");
        XessFrame f = frame_in;
        f.color = ctx.texture(scene); f.depth = ctx.texture(device_depth); f.motion = ctx.texture(velocity); f.mask = ctx.texture(mask); f.output = ctx.texture(out);
        std::string err;
        if (!xess_execute(*context, ctx.list, f, err)) {
            core::emit(core::Severity::Error, "renderer", "XeSS: " + err);
            const r::TextureBarrier writes[] = {{f.output, r::ResourceState::ShaderWrite, r::ResourceState::ShaderWrite}};
            ctx.list.barrier(writes, {});
            xess_fallback(device_, ctx.list, in->fallback_pipeline, in->slot_output, f.color, f.output, linear, dw, dh);
            xess_execute_failed_.store(true);
        }
    };
    (void)graph.add_pass(std::move(p));
    return out;
}

void xess_fallback(r::Device& device, r::CommandList& list, r::PipelineHandle pipeline, std::uint32_t slot,
                   r::TextureHandle color, r::TextureHandle output, std::uint32_t sampler, std::uint32_t width, std::uint32_t height) {
    list.set_pipeline(pipeline);
    list.set_parameter_texture(r::BindingKind::StorageTexture, slot, output, r::TextureRange{});
    const std::uint32_t push[8] = {device.bindless_index(color), sampler, width, height};
    list.push_constants(std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t*>(push), sizeof push));
    list.dispatch((width + kGroup - 1) / kGroup, (height + kGroup - 1) / kGroup, 1);
}

void Renderer::retire_xess() {
    if (xess_ != nullptr) retired_xess_.push_back({std::exchange(xess_, nullptr), device_.frame_index()});
}

void Renderer::settle_xess() {
    if (xess_inputs_ && xess_inputs_->prepare.done() && upscaler_status_.requested != UpscalerBackend::Xess &&
        !(asks_next_settings_ && next_settings_->keyed.upscaler == UpscalerBackend::Xess)) {
        xess_inputs_->prepare.reset();
        xess_destroy(std::exchange(xess_inputs_->next, nullptr), false);
    }
    std::erase_if(retired_xess_, [&](const RetiredXess& old) {
        if (device_.frame_index() - old.frame <= device_.frames_in_flight()) return false;
        xess_destroy(old.context, false);
        return true;
    });
}

void Renderer::release_upscaler(UpscalerBackend previous) noexcept {
    const bool teardown = previous == UpscalerBackend::None;
    if (teardown || previous == UpscalerBackend::Fsr) fsr_release();
    if (previous == UpscalerBackend::Fsr) return;
    if (teardown) {
        xess_destroy(std::exchange(xess_, nullptr));
        for (const auto& old : retired_xess_) xess_destroy(old.context);
        retired_xess_.clear();
    } else retire_xess();
    if (xess_inputs_) {
        if (!teardown && xess_inputs_->prepare.started()) return;
        xess_inputs_->prepare.reset();
        xess_destroy(xess_inputs_->next, false);
        xess_inputs_->build.reset();
        if (xess_inputs_->pipeline.valid()) device_.destroy(xess_inputs_->pipeline);
        if (xess_inputs_->fallback_pipeline.valid()) device_.destroy(xess_inputs_->fallback_pipeline);
        xess_inputs_.reset();
    }
}

}  // namespace jage::renderer
