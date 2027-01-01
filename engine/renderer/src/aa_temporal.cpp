// source: li2023, own, manual 15 "Temporal anti-aliasing"

// The temporal method's jitter, raster and cull projections and its resolve (manual 15, "Temporal anti-aliasing").
#include <algorithm>
#include <cmath>
#include <cstring>

#include "jage/renderer/camera_depth.hpp"
#include "jage/core/diagnostics.hpp"
#include "jage/core/profiler.hpp"
#include "jage/renderer/renderer.hpp"
#include "shader_internal.hpp"

namespace jage::renderer {
namespace r = rhi;
namespace rg = rendergraph;

namespace {
void jitter_ndc(Jitter& j, std::uint32_t width, std::uint32_t height) noexcept {
    const double w = static_cast<double>(std::max(1u, width)), h = static_cast<double>(std::max(1u, height));
    j.ndc[0] = static_cast<float>(2.0 * static_cast<double>(j.pixels[0]) / w);
    j.ndc[1] = static_cast<float>(-2.0 * static_cast<double>(j.pixels[1]) / h);
}

// The rigid map between two views from `to_clip`, the second one's view projection after the first one's view: its projection taken off again.
Mat4 view_of_clip(const Mat4& projection, const Mat4& to_clip, bool orthographic) noexcept {
    Mat4 v;
    for (int c = 0; c < 4; ++c) {
        const float* in = &to_clip.m[c * 4];
        const float one = c == 3 ? 1.0f : 0.0f;
        const float z = orthographic ? (in[2] - projection.m[14] * one) / projection.m[10] : -in[3];
        v.m[c * 4 + 0] = (in[0] - (orthographic ? projection.m[12] * one : projection.m[8] * z)) / projection.m[0];
        v.m[c * 4 + 1] = (in[1] - (orthographic ? projection.m[13] * one : projection.m[9] * z)) / projection.m[5];
        v.m[c * 4 + 2] = z;
        v.m[c * 4 + 3] = one;
    }
    return v;
}
}  // namespace

Jitter temporal_jitter(std::uint32_t frames_since_reset, const FrameSizes& sizes, std::uint32_t phases) noexcept {
    const double ratio = static_cast<double>(std::max(1u, sizes.output_width)) / static_cast<double>(std::max(1u, sizes.render_width));
    const double wanted = std::ceil(8.0 * ratio * ratio);
    Jitter j{};
    j.phases = phases != 0 ? phases : wanted >= 64.0 ? 64u : std::max(1u, static_cast<std::uint32_t>(wanted));
    j.phase = frames_since_reset % j.phases;
    j.pixels[0] = static_cast<float>(halton(j.phase + 1u, 2) - 0.5);
    j.pixels[1] = static_cast<float>(halton(j.phase + 1u, 3) - 0.5);
    jitter_ndc(j, sizes.render_width, sizes.render_height);
    return j;
}

Jitter fixed_jitter(float pixels_x, float pixels_y, std::uint32_t width, std::uint32_t height) noexcept {
    Jitter j{};
    j.phases = 1;
    j.pixels[0] = pixels_x;
    j.pixels[1] = pixels_y;
    jitter_ndc(j, width, height);
    return j;
}

Mat4 with_jitter(const Mat4& projection, const float ndc[2]) noexcept {
    Mat4 p = projection;
    for (int c = 0; c < 4; ++c) {
        p.m[c * 4 + 0] += ndc[0] * projection.m[c * 4 + 3];
        p.m[c * 4 + 1] += ndc[1] * projection.m[c * 4 + 3];
    }
    return p;
}

float temporal_fade_phase(const Jitter& jitter) noexcept {
    if (jitter.phases <= 1) return 0.0f;
    const double phases = static_cast<double>(jitter.phases);
    return static_cast<float>((std::floor(halton(jitter.phase, 2) * phases) + 0.5) / phases);
}

Mat4 padded_projection(const Mat4& projection, std::uint32_t width, std::uint32_t height, float pad) noexcept {
    const float w = static_cast<float>(std::max(1u, width)), h = static_cast<float>(std::max(1u, height));
    const float sx = w / (w + 2.0f * pad), sy = h / (h + 2.0f * pad);
    Mat4 p = projection;
    for (int c = 0; c < 4; ++c) {
        p.m[c * 4 + 0] = sx * projection.m[c * 4 + 0];
        p.m[c * 4 + 1] = sy * projection.m[c * 4 + 1];
    }
    return p;
}

bool temporal_capable(const rhi::Capabilities& caps) noexcept { return caps.independent_blend && caps.hdr_targets; }

bool Renderer::temporal_asked(const RenderSettings& settings) const noexcept {
    return (settings.aa_method == AaMethod::Temporal || settings.upscaler != UpscalerBackend::None) && temporal_capable(device_.capabilities()) && scene_hdr_active(settings);
}

bool Renderer::covered_inputs(const RenderSettings& settings, std::uint32_t samples) const noexcept {
    if (census_running_ || census_form_held_) return census_covered_;
    if (temporal_asked(settings)) return false;
    if (samples > 1) return true;
    const std::uint32_t screen = capturing_ ? screen_msaa_ : secondary_ ? std::min(settings.msaa, screen_msaa_) : 1u;
    return rhi::supported_samples(device_.capabilities(), screen) > 1;
}

bool Renderer::temporal_method(const RenderSettings& settings) const noexcept {
    const bool upscaling = settings.upscaler != UpscalerBackend::None && !secondary_ && !capturing_;
    return (settings.aa_method == AaMethod::Temporal || upscaling) && jitter_allowed(settings) && temporal_capable(device_.capabilities()) && scene_hdr_active(settings);
}

bool Renderer::overlay_keeps_motion(const RenderSettings& settings) const noexcept {
    return is_view_mode_overlay(settings.debug_view) && settings.aa_method == AaMethod::Temporal && !settings.exposure_debug && !settings.reference_offset && !capturing_ && history() &&
           camera_.camera.target_texture.id == 0 && temporal_capable(device_.capabilities()) && scene_hdr_active(settings);
}

void Renderer::begin_jitter(const RenderSettings& settings, const Mat4& projection) {
    frame_upscaler_ = UpscalerBackend::None;
    frame_upscaled_ = false;
    const bool screen = !capturing_ && camera_.camera.target_texture.id == 0;
    if (settings.aa_method == AaMethod::Temporal) log_refusal("aa.method");
    frame_temporal_ = temporal_method(settings) && (history() || secondary_) && screen && !settings.reference_offset && temporal_ready(settings);
    const bool reference = settings.reference_offset && reads_history() && screen;
    if (temporal_) temporal_->prepared = false;
    if (frame_temporal_) prepare_temporal(settings);
    frame_jitter_ = Jitter{};
    frame_jitter_.phases = 1;
    const std::uint32_t out_w = frame_upscaler_ != UpscalerBackend::None && settings.display_width != 0 ? settings.display_width : settings.width;
    const std::uint32_t out_h = frame_upscaler_ != UpscalerBackend::None && settings.display_height != 0 ? settings.display_height : settings.height;
    const std::uint32_t phases = frame_upscaler_ != UpscalerBackend::None ? upscaler_jitter_phases(frame_upscaler_, settings.width, out_w) : 0u;
    if (frame_temporal_) frame_jitter_ = temporal_jitter(temporal_->frames, FrameSizes{settings.width, settings.height, out_w, out_h}, phases);
    else if (reference) frame_jitter_ = fixed_jitter(settings.reference_offset_pixels[0], settings.reference_offset_pixels[1], settings.width, settings.height);
    frame_jittered_ = frame_temporal_ || reference;
    raster_projection_ = frame_jittered_ ? with_jitter(projection, frame_jitter_.ndc) : projection;
    const auto depth = camera_depth(device_);
    const auto& lens = camera_.camera;
    raster_projection_ = planar_clip_ ? depth.oblique(oblique_projection(projection, *planar_clip_))
                                      : depth.projection(raster_projection_, lens.near_plane, lens.far_plane, lens.orthographic);
    cull_projection_ = frame_jittered_ ? padded_projection(projection, settings.width, settings.height, 1.0f) : projection;
    if (history()) {
        stats_.upscaler = UpscalerBackend::None;
        const bool resolve = frame_temporal_ && frame_upscaler_ == UpscalerBackend::None;
        stats_.aa_method = static_cast<std::uint32_t>(resolve ? AaMethod::Temporal : frame_upscaler_ != UpscalerBackend::None || settings.aa_method == AaMethod::Temporal ? AaMethod::None : settings.aa_method);
        stats_.jitter_phase = frame_temporal_ ? frame_jitter_.phase : 0;
        stats_.history_valid = frame_temporal_ && !temporal_->reset;
        stats_.history_resets = temporal_ ? temporal_->resets : 0;
        stats_.aa_bytes = (temporal_ ? temporal_->bytes : 0) + lower_temporal_bytes_;
        core::counter("aa-history-bytes", "renderer", static_cast<std::int64_t>(stats_.aa_bytes));
        core::counter("aa-jitter-phase", "renderer", static_cast<std::int64_t>(stats_.jitter_phase));
        core::counter("aa-history-resets", "renderer", static_cast<std::int64_t>(stats_.history_resets));
    }
}

namespace {
constexpr const char* kResolveNames[2][2] = {{"aa_temporal_low", "aa_temporal_low_view"}, {"aa_temporal_high", "aa_temporal_high_view"}};
constexpr std::string_view kResolveShader = "temporal_resolve.slang";
constexpr std::string_view kSharpenShader = "aa_sharpen.slang";
std::vector<std::string> resolve_defines(int quality) { return {quality == 1 ? "JAGE_TEMPORAL_HIGH=1" : "JAGE_TEMPORAL_HIGH=0"}; }
}  // namespace

void Renderer::collect_temporal_shaders(std::vector<shaders::CompileRequest>& out) const {
    if (!temporal_capable(device_.capabilities())) return;
    const std::source_location where = std::source_location::current();
    out.push_back(shader_request(device_, fullscreen_vertex_file(kSharpenShader), "vsMain", r::ShaderStage::Vertex, {}, {}, where));
    out.push_back(shader_request(device_, kSharpenShader, "fsMain", r::ShaderStage::Fragment, {}, {}, where));
    for (int q = 0; q < 2; ++q) {
        if (q == 1 && !device_.capabilities().texture_gather) continue;
        out.push_back(shader_request(device_, kResolveShader, "vsMain", r::ShaderStage::Vertex, resolve_defines(q), {}, where));
        for (const char* entry : {"fsResolve", "fsResolveView"}) out.push_back(shader_request(device_, kResolveShader, entry, r::ShaderStage::Fragment, resolve_defines(q), {}, where));
    }
}

bool Renderer::init_temporal(std::string& error) {
    JAGE_PROFILE_ZONE("renderer.init-temporal", "renderer");
    if (!temporal_capable(device_.capabilities())) return true;
    std::unique_ptr<PostProgram> sharpen = make_post_program(device_, kSharpenShader, "fsMain", r::Format::RGBA16Float, 1, Blend::None, error);
    if (sharpen == nullptr) return false;
    post_programs_["aa_sharpen"] = std::move(sharpen);
    for (int q = 0; q < 2; ++q) {
        if (q == 1 && !device_.capabilities().texture_gather) continue;
        for (int view = 0; view < 2; ++view) {
            auto p = std::make_unique<PostProgram>();
            p->vs = std::make_unique<Shader>(); p->fs = std::make_unique<Shader>();
            if (!build_shader(device_, kResolveShader, "vsMain", r::ShaderStage::Vertex, resolve_defines(q), *p->vs, error)) return false;
            if (!build_shader(device_, kResolveShader, view == 1 ? "fsResolveView" : "fsResolve", r::ShaderStage::Fragment, resolve_defines(q), *p->fs, error)) return false;
            p->slot_grading = p->fs->slot("gParams");
            r::GraphicsPipelineDesc pd;
            pd.vertex = p->vs->object.get(); pd.fragment = p->fs->object.get();
            pd.raster.cull = r::CullMode::None;
            pd.color_count = view == 1 ? 4 : 3;
            pd.color_formats[0] = r::Format::RGBA16Float;
            pd.color_formats[1] = r::Format::R8Unorm;
            pd.color_formats[2] = r::Format::RGBA16Float;
            if (view == 1) pd.color_formats[3] = r::Format::RGBA16Float;
            pd.depth_format = r::Format::Unknown;
            pd.samples = 1;
            pd.name = kResolveNames[q][view];
            p->lazy.describe(device_, pd);
            post_programs_[kResolveNames[q][view]] = std::move(p);
        }
    }
    return true;
}

// high's depth test gathers: a device without texture gathers resolves at low and says so once
AaTemporalQuality Renderer::temporal_quality(const RenderSettings& settings) {
    if (settings.aa_temporal_quality != AaTemporalQuality::High || device_.capabilities().texture_gather) return settings.aa_temporal_quality;
    if ((refusals_logged_ & 16u) == 0) {
        refusals_logged_ |= 16u;
        core::emit(core::Severity::Info, "renderer", "aa.temporal_quality high: the device has no texture gather for the depth test; the resolve runs at low");
    }
    return AaTemporalQuality::Low;
}

bool Renderer::temporal_ready(const RenderSettings& settings) {
    if (settings.upscaler != UpscalerBackend::None && history()) {
        if (upscaler_ready(settings.upscaler)) {
            frame_upscaler_ = settings.upscaler;
            return true;
        }
        upscaler_status_.active = UpscalerBackend::None;
        const std::string failure = settings.upscaler == UpscalerBackend::Fsr ? fsr_refusal() : upscaler_failure_;
        upscaler_status_.preparing = failure.empty();
        upscaler_status_.reason = failure.empty() ? "the upscaler pipelines are building" : failure;
        if (settings.aa_method != AaMethod::Temporal) return false;
    }
    const int q = temporal_quality(settings) == AaTemporalQuality::High ? 1 : 0;
    const bool view = settings.debug_view == kHistoryWeightDebugView || settings.debug_view == kHistoryRejectionDebugView;
    return post_programs_ready({kResolveNames[q][view ? 1 : 0]});
}

void Renderer::release_temporal() noexcept {
    if (!temporal_) return;
    release_temporal(*temporal_);
}

void Renderer::release_temporal(TemporalState& st) noexcept {
    for (int k = 0; k < 2; ++k) {
        for (r::TextureHandle* t : {&st.color[k], &st.count[k], &st.motion[k], &st.depth[k]}) {
            if (t->valid()) device_.destroy(*t);
            *t = r::TextureHandle{};
        }
    }
    st.width = st.height = 0;
    st.display_width = st.display_height = 0;
    st.upscaler = UpscalerBackend::None;
    st.bytes = 0;
    st.resolved = false;
}

// A frame camera frame without the method: after frames_in_flight of them no command names the histories and they are released.
void Renderer::settle_temporal() {
    if (xess_inputs_ || !retired_xess_.empty()) settle_xess();
    if (!temporal_ || temporal_->prepared || temporal_->width == 0) return;
    if (++temporal_->idle <= device_.frames_in_flight()) return;
    if (temporal_->upscaler != UpscalerBackend::None) release_upscaler(temporal_->upscaler);
    release_temporal();
}

void Renderer::prepare_temporal(const RenderSettings& settings) {
    if (!temporal_) temporal_ = std::make_unique<TemporalState>();
    TemporalState& st = *temporal_;
    const AaTemporalQuality quality = temporal_quality(settings);
    const bool high = quality == AaTemporalQuality::High;
    const bool upscale = frame_upscaler_ != UpscalerBackend::None;
    const std::uint32_t display_w = upscale ? (settings.display_width != 0 ? settings.display_width : settings.width) : 0u;
    const std::uint32_t display_h = upscale ? (settings.display_height != 0 ? settings.display_height : settings.height) : 0u;
    const bool sized = st.width == settings.width && st.height == settings.height && st.upscaler == frame_upscaler_ && st.display_width == display_w && st.display_height == display_h &&
                       (upscale || (st.quality == quality && st.color[0].valid()));
    // the reset list of the manual: nothing of the last frame is read on such a frame
    st.reset = !sized || !st.resolved || frame_cut_ || (secondary_ ? lower_temporal_cut_ : temporal_cut_) || st.last_frame + 1 != frame_ || st.world != world_switches_ || st.orthographic != camera_.camera.orthographic;
    if (secondary_) lower_temporal_cut_ = false;
    else temporal_cut_ = false;
    if (!sized) {
        if (st.upscaler != UpscalerBackend::None && st.upscaler != frame_upscaler_) release_upscaler(st.upscaler);
        release_temporal();
        st.width = settings.width; st.height = settings.height;
        st.display_width = display_w; st.display_height = display_h;
        st.upscaler = frame_upscaler_;
    }
    if (!sized && !upscale) {
        r::TextureDesc td;
        td.width = settings.width; td.height = settings.height;
        td.usage = r::TextureUsage::RenderTarget | r::TextureUsage::Sampled | r::TextureUsage::Bindless;
        const std::uint64_t pixels = static_cast<std::uint64_t>(settings.width) * settings.height;
        for (int k = 0; k < 2; ++k) {
            td.format = r::Format::RGBA16Float; td.name = k == 0 ? "aa-history-0" : "aa-history-1";
            td.usage = r::TextureUsage::RenderTarget | r::TextureUsage::Sampled | r::TextureUsage::Bindless | r::TextureUsage::CopySource;
            st.color[k] = device_.create_texture(td);
            td.usage = r::TextureUsage::RenderTarget | r::TextureUsage::Sampled | r::TextureUsage::Bindless;
            td.format = r::Format::R8Unorm; td.name = k == 0 ? "aa-count-0" : "aa-count-1";
            st.count[k] = device_.create_texture(td);
            td.format = motion_format(1); td.name = k == 0 ? "aa-motion-0" : "aa-motion-1";
            td.usage = td.usage | r::TextureUsage::CopySource;
            st.motion[k] = device_.create_texture(td);
            st.bytes += pixels * (8 + 1 + 8);
            if (high) {
                td.format = r::Format::R32Float; td.name = k == 0 ? "aa-depth-0" : "aa-depth-1";
                st.depth[k] = device_.create_texture(td);
                st.bytes += pixels * 4;
            }
            st.color_state[k] = st.count_state[k] = st.motion_state[k] = st.depth_state[k] = r::ResourceState::Undefined;
        }
        st.quality = quality;
    }
    if (st.reset) { st.frames = 0; ++st.resets; }
    st.write = 1u - st.write;
    st.last_frame = frame_;
    st.world = world_switches_;
    st.orthographic = camera_.camera.orthographic;
    st.resolved = false;
    st.prepared = true;
    st.idle = 0;
}

void Renderer::import_temporal_targets(rg::Graph& graph, rg::TextureId& velocity, rg::TextureId& linear_depth) {
    TemporalState& st = *temporal_;
    velocity = graph.import_texture(st.motion[st.write], st.motion_state[st.write], "scene-velocity");
    graph.export_resource(velocity, r::ResourceState::ShaderRead);
    st.motion_state[st.write] = r::ResourceState::ShaderRead;
    if (st.depth[st.write].valid()) {
        linear_depth = graph.import_texture(st.depth[st.write], st.depth_state[st.write], "scene-linear-depth");
        graph.export_resource(linear_depth, r::ResourceState::ShaderRead);
        st.depth_state[st.write] = r::ResourceState::ShaderRead;
    }
}

rg::TextureId Renderer::add_temporal_resolve(rg::Graph& graph, rg::TextureId scene, rg::TextureId velocity, rg::TextureId depth, const RenderSettings& settings) {
    temporal_view_ = rg::TextureId{};
    if (!frame_temporal_ || !temporal_ || !temporal_->prepared || !velocity.valid() || !depth.valid()) return scene;
    TemporalState& st = *temporal_;
    const bool high = st.quality == AaTemporalQuality::High;
    const bool view = settings.debug_view == kHistoryWeightDebugView || settings.debug_view == kHistoryRejectionDebugView;
    const auto found = post_programs_.find(kResolveNames[high ? 1 : 0][view ? 1 : 0]);
    if (found == post_programs_.end()) return scene;
    const PostProgram* prog = found->second.get();
    const std::uint32_t w = settings.width, h = settings.height, write = st.write, read = 1u - write;
    const bool reset = st.reset;
    struct Params { float size[4]; float state[4]; float lens[4]; float range[4]; float jitter[4]; float to_previous[16]; float to_earlier[16]; float offset[4]; } params{};
    params.size[0] = static_cast<float>(w); params.size[1] = static_cast<float>(h); params.size[2] = 1.0f / static_cast<float>(w); params.size[3] = 1.0f / static_cast<float>(h);
    params.state[0] = st.pre_exposure > 0 ? frame_pre_exposure_ / st.pre_exposure : 1.0f;
    params.state[1] = reset ? 1.0f : 0.0f;
    params.state[2] = view ? static_cast<float>(settings.debug_view) : 0.0f;
    params.state[3] = static_cast<float>(st.frames & 1023u);
    const bool ortho = camera_.camera.orthographic;
    const Mat4& proj = raster_projection_;
    params.lens[0] = proj.m[0]; params.lens[1] = proj.m[5]; params.lens[2] = ortho ? proj.m[12] : proj.m[8]; params.lens[3] = ortho ? proj.m[13] : proj.m[9];
    params.range[0] = camera_.camera.far_plane; params.range[1] = ortho ? 1.0f : 0.0f; params.range[2] = frame_projection_.m[10]; params.range[3] = frame_projection_.m[14];
    params.jitter[0] = (frame_previous_jitter_.pixels[0] - frame_jitter_.pixels[0]) / static_cast<float>(w);
    params.jitter[1] = (frame_previous_jitter_.pixels[1] - frame_jitter_.pixels[1]) / static_cast<float>(h);
    params.jitter[2] = settings.aa_temporal_floor ? 1.0f : 0.0f;
    params.jitter[3] = frame_pre_exposure_ > 0 ? 1.0f / frame_pre_exposure_ : 1.0f;
    const Mat4 to_previous = frame_prev_view_projection_ * frame_view_.inverse();
    std::memcpy(params.to_previous, to_previous.m, 64);
    // the view space of this frame into the last one's by the clip space both share, then on as the last frame's surfaces went
    const Mat4 to_earlier = reset ? to_previous : st.to_previous * view_of_clip(st.projection, to_previous, ortho);
    std::memcpy(params.to_earlier, to_earlier.m, 64);
    params.offset[0] = frame_jitter_.pixels[0]; params.offset[1] = frame_jitter_.pixels[1];
    st.to_previous = to_previous;
    st.projection = frame_projection_;
    st.pre_exposure = frame_pre_exposure_;
    const rg::BufferId params_id = frame_constants(graph, std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t*>(&params), sizeof params), "aa-temporal-params");
    const rg::TextureId out_color = graph.import_texture(st.color[write], st.color_state[write], "aa-history");
    const rg::TextureId out_count = graph.import_texture(st.count[write], st.count_state[write], "aa-count");
    // a reset frame binds this frame's targets where the last frame's would be and reads none of them
    rg::TextureId prev_color = scene, prev_count = scene, prev_motion = velocity, prev_depth = depth;
    if (!reset) {
        prev_color = graph.import_texture(st.color[read], st.color_state[read], "aa-history-prev");
        prev_count = graph.import_texture(st.count[read], st.count_state[read], "aa-count-prev");
        prev_motion = graph.import_texture(st.motion[read], st.motion_state[read], "aa-motion-prev");
        if (high) prev_depth = graph.import_texture(st.depth[read], st.depth_state[read], "aa-depth-prev");
    }
    post_pass_names_.push_back("aa-temporal");
    rg::PassDesc p;
    p.name = post_pass_names_.back();
    rg::PassAttachment a;
    a.texture = out_color; a.load = r::LoadOp::DontCare; a.store = r::StoreOp::Store;
    p.colors.push_back(a);
    a.texture = out_count;
    p.colors.push_back(a);
    // what the rest of the stack reads: the history with its young edges smoothed
    const rg::TextureId shown = post_texture(graph, w, h, "aa-shown", r::Format::RGBA16Float);
    a.texture = shown;
    p.colors.push_back(a);
    if (view) {
        temporal_view_ = post_texture(graph, w, h, "aa-history-view", r::Format::RGBA16Float);
        a.texture = temporal_view_;
        p.colors.push_back(a);
    }
    for (const rg::TextureId t : {scene, depth, velocity}) p.reads.push_back(rg::ResourceUse{t, rg::Access::ShaderRead});
    if (!reset) for (const rg::TextureId t : {prev_color, prev_count, prev_motion}) p.reads.push_back(rg::ResourceUse{t, rg::Access::ShaderRead});
    if (!reset && high) p.reads.push_back(rg::ResourceUse{prev_depth, rg::Access::ShaderRead});
    p.reads.push_back(rg::ResourceUse{params_id, rg::Access::ShaderRead});
    const std::uint32_t linear = sampler_index(true, false), point = sampler_index(false, false);
    p.execute = [this, prog, w, h, scene, depth, velocity, prev_color, prev_count, prev_motion, prev_depth, params_id, linear, point](rg::PassContext& ctx) {
        JAGE_PROFILE_ZONE("renderer.aa_temporal", "renderer");
        ctx.list.set_viewport(r::Viewport{0, 0, static_cast<float>(w), static_cast<float>(h), 0, 1});
        ctx.list.set_scissor(r::Rect{0, 0, w, h});
        ctx.list.set_pipeline(prog->pipeline());
        ctx.list.set_parameter_buffer(r::BindingKind::ConstantBuffer, prog->slot_grading, ctx.buffer(params_id), 0);
        struct Push { std::uint32_t color, depth, motion, history, count, prev_motion, prev_depth, linear_sampler, point_sampler, pad0, pad1, pad2; } push{};
        push.color = device_.bindless_index(ctx.texture(scene)); push.depth = device_.bindless_index(ctx.texture(depth)); push.motion = device_.bindless_index(ctx.texture(velocity));
        push.history = device_.bindless_index(ctx.texture(prev_color)); push.count = device_.bindless_index(ctx.texture(prev_count));
        push.prev_motion = device_.bindless_index(ctx.texture(prev_motion)); push.prev_depth = device_.bindless_index(ctx.texture(prev_depth));
        push.linear_sampler = linear; push.point_sampler = point;
        ctx.list.push_constants(std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t*>(&push), sizeof push));
        ctx.list.draw(3, 1, 0, 0);
    };
    (void)graph.add_pass(std::move(p));
    graph.export_resource(out_color, r::ResourceState::ShaderRead);
    graph.export_resource(out_count, r::ResourceState::ShaderRead);
    st.color_state[write] = st.count_state[write] = r::ResourceState::ShaderRead;
    if (!reset) {
        for (const rg::TextureId t : {prev_color, prev_count, prev_motion}) graph.export_resource(t, r::ResourceState::ShaderRead);
        if (high) graph.export_resource(prev_depth, r::ResourceState::ShaderRead);
    }
    st.resolved = true;
    ++st.frames;
    ++stats_.post_passes;
    return shown;
}

std::uint32_t Renderer::forward_samples(const RenderSettings& settings, const Camera& camera) const noexcept {
    if (temporal_method(settings) && !settings.reference_offset && !capturing_ && camera.target_texture.id == 0) return 1;
    return rhi::supported_samples(device_.capabilities(), std::min(settings.msaa, camera.msaa));
}

rendergraph::TextureId Renderer::reactive_target(const FeatureFrame& frame) const noexcept {
    return frame.temporal && frame.samples == 1 && forward_form_ == kFormMotion ? frame.velocity : rendergraph::TextureId{};
}

void Renderer::set_temporal_view(FeatureFrame& frame) const noexcept {
    frame.cull_projection = cull_projection_;
    frame.prev_raster_view_projection = frame_prev_raster_view_projection_;
    frame.jitter = frame_jitter_;
    frame.previous_jitter = frame_previous_jitter_;
    frame.temporal = frame_temporal_;
    frame.advance_history = history();
}

}  // namespace jage::renderer
