// source: own, manual 15 "Final gather"
#include "jage/renderer/renderer.hpp"

#include <algorithm>
#include <array>
#include <cstring>
#include <map>

#include "shader_internal.hpp"
#include "jage/core/detmath.hpp"
#include "jage/core/diagnostics.hpp"
#include "jage/core/profiler.hpp"

namespace jage::renderer {
namespace r = rhi;
namespace rg = rendergraph;
namespace {
using U4 = std::array<std::uint32_t, 4>;
using F4 = std::array<float, 4>;
constexpr auto kFormat = r::Format::RGBA16Float;
constexpr auto kUsage = r::TextureUsage::Bindless | r::TextureUsage::Sampled;
constexpr std::uint32_t kMissing = 0xFFFFFFFFu;

struct JageParams {
    U4 size, grid, lit, guide;
    F4 eye, anchor, projection, trace, exposure, shift;
    Mat4 world, view_projection, previous;
    F4 events[4], rotations[16];
    DepthPyramidInfo pyramid;
};

struct JageTexture {
    r::TextureHandle handle;
    r::ResourceState state = r::ResourceState::Undefined;
    rg::TextureId id;
    std::uint32_t w = 0, h = 0;
    void destroy(r::Device& dev) {
        if (handle.valid()) dev.destroy(handle);
        *this = {};
    }
    void import(rg::Graph& graph, std::string_view name) {
        id = graph.import_texture(handle, state, name);
        graph.export_resource(id, r::ResourceState::ShaderRead);
        state = r::ResourceState::ShaderRead;
    }
};

struct JageCamera {
    JageTexture lit[4], history[2], moments[2], guide[2], result;
    std::uint32_t width = 0, height = 0, phase = 0, frame = 0, mips = 0;
    std::uint64_t world = 0, bytes = 0;
    std::uint32_t epoch = 0;
    Mat4 previous;
    schema::Vec3 origin{}, eye{};
    float exposure = 1, far_plane = 1;
    std::array<std::array<double, 4>, 4> events{};
    std::array<std::uint32_t, 4> expires{};
    void release(r::Device& dev) {
        for (auto& t : lit) t.destroy(dev);
        for (auto& t : history) t.destroy(dev);
        for (auto& t : moments) t.destroy(dev);
        for (auto& t : guide) t.destroy(dev);
        result.destroy(dev);
        *this = {};
    }
    bool resize(r::Device& dev, std::uint32_t w, std::uint32_t h, bool high) {
        if (width == w && height == h && mips == (high ? 4u : 3u)) return true;
        release(dev);
        width = w;
        height = h;
        mips = high ? 4u : 3u;
        auto make = [&](JageTexture& t, std::string_view name, std::uint32_t div, bool rt = false) {
            r::TextureDesc d;
            d.width = t.w = (w + div - 1) / div;
            d.height = t.h = (h + div - 1) / div;
            d.format = kFormat;
            d.name = name;
            d.usage = kUsage | (rt ? r::TextureUsage::RenderTarget : r::TextureUsage::Storage);
            t.handle = dev.create_texture(d);
            bytes += 8ull * d.width * d.height;
            return t.handle.valid();
        };
        bool ok = make(result, "gi-result", 1, true);
        for (std::uint32_t i = 0; i < mips; ++i) ok = ok && make(lit[i], "gi-lit", 2u << i);
        for (auto& t : history) ok = ok && make(t, "gi-history", high ? 2 : 4);
        for (auto& t : moments) ok = ok && make(t, "gi-moments", high ? 2 : 4);
        for (auto& t : guide) ok = ok && make(t, "gi-guide", high ? 16 : 32);  // a texel for each 8 x 8 group of the trace
        if (!ok) release(dev);
        return ok;
    }
};

struct JageKernel {
    Renderer::Shader shader;
    r::PipelineHandle pipeline;
    bool build(r::Device& dev, std::string_view file, std::string_view entry, std::string& error) {
        if (!build_shader(dev, file, entry, r::ShaderStage::Compute, shader, error)) return false;
        r::ComputePipelineDesc cd;
        cd.compute = shader.object.get();
        cd.name = entry;
        pipeline = dev.create_compute_pipeline(cd);
        if (!pipeline.valid()) error = "pipeline creation failed for " + std::string(entry);
        return pipeline.valid();
    }
    void bind(rg::PassContext& c, rg::BufferId params, rg::TextureId out) const {
        c.list.set_pipeline(pipeline);
        c.list.set_parameter_buffer(r::BindingKind::ConstantBuffer, shader.slot("gParams"), c.buffer(params), 0);
        c.list.set_parameter_texture(r::BindingKind::StorageTexture, shader.slot("gOut"), c.texture(out), {});
    }
};

void dispatch(rg::PassContext& ctx, const std::array<std::uint32_t, 8>& push, std::uint32_t w, std::uint32_t h) {
    ctx.list.push_constants({reinterpret_cast<const std::uint8_t*>(push.data()), sizeof push});
    ctx.list.dispatch((w + 7) / 8, (h + 7) / 8, 1);
}
auto push_words(std::uint32_t mode, bool ao = false) {
    return [mode, ao](const std::uint32_t* indices, std::uint32_t, std::uint8_t* out) {
        const std::uint32_t words[8] = {indices[0], indices[1], indices[2], indices[3], mode, ao ? indices[4] : kMissing, 0, 0};
        std::memcpy(out, words, sizeof words);
        return sizeof words;
    };
}
}  // namespace

struct Renderer::JageGather {
    r::Device& device;
    JageKernel trace, temporal, capture, reduce;
    PostProgram* spatial = nullptr;
    PostProgram* upsample = nullptr;
    PostProgram* overlay = nullptr;
    std::map<std::uint64_t, JageCamera> cameras;
    JageCamera* active = nullptr;
    std::uint32_t screen_frame = 0;
    rg::TextureId raw, length;
    rg::BufferId params;
    std::string error;
    bool reported = false;
    r::OffFrameBuild build;
    explicit JageGather(r::Device& dev) : device(dev) {}
    ~JageGather() {
        build.wait();
        for (auto& [id, c] : cameras) c.release(device);
        for (auto* k : {&trace, &temporal, &capture, &reduce}) if (k->pipeline.valid()) device.destroy(k->pipeline);
    }
    bool ready(Renderer& renderer) {
        if (!build.ready(device, [this] {
            if (!trace.build(device, "jage_gi_trace.slang", "csGather", error)) return;
            if (!temporal.build(device, "jage_gi_temporal.slang", "csTemporal", error)) return;
            if (!capture.build(device, "jage_gi_capture.slang", "csCapture", error)) return;
            reduce.build(device, "jage_gi_capture.slang", "csReduce", error);
        })) return false;
        if (!reduce.pipeline.valid()) return false;
        auto program = [&](PostProgram*& p, std::string_view name) {
            if (!p) p = renderer.fullscreen_program("jage_gi_filter.slang", name, kFormat, 1, Blend::None, error);
            return p && renderer.program_ready_off_frame(*p);
        };
        return program(spatial, "fsSpatial") && program(upsample, "fsUpsample") && program(overlay, "fsOverlay");
    }
};

void Renderer::reset_gather() noexcept {
    if (gather_) for (auto& [id, c] : gather_->cameras) {
        c.phase = 0;
        c.expires = {};
    }
}

void Renderer::reserve_gather(const RenderSettings& s, const PixelRect& rect) {
    if (gather_) {
        ++gather_->screen_frame;
        std::erase_if(gather_->cameras, [&](auto& item) {
            if (s.final_gather != FinalGather::Off && gather_->screen_frame - item.second.frame < 60u) return false;
            item.second.release(device_);
            return true;
        });
    }
    if (s.final_gather == FinalGather::Off || s.gi_bounce == GiBounce::Off || !gather_gate_.empty() || !scene_clipmap_ || !scene_clipmap_->has_light_field()) return;
    if (gather_refused_) { gather_gate_ = "allocation refused"; return; }
    if (!s.depth_normals_prepass || depth_pyramid_uses_texture() || depth_pyramid_texture_format() == r::Format::Unknown ||
        !device_.supports_format(kFormat, r::TextureUsage::RenderTarget | r::TextureUsage::Sampled)) {
        gather_gate_ = "no depth pyramid";
        return;
    }
    std::string error;
    if (!depth_pyramid_pipelines(error)) { gather_gate_ = "depth pipeline"; return; }
    if (!gather_) gather_ = std::make_shared<JageGather>(device_);
    if (!gather_->ready(*this)) {
        gather_gate_ = "gather pipeline";
        if (gather_->build.done() && !gather_->error.empty() && !gather_->reported) {
            core::emit(core::Severity::Warning, "renderer", "final gather: " + gather_->error);
            gather_->reported = true;
        }
        return;
    }
    auto reserve = [&](const ExtractedCamera& camera, std::uint32_t width, std::uint32_t height) {
        return gather_->cameras[camera.entity].resize(device_, width, height, s.final_gather == FinalGather::High);
    };
    const auto size = render_scale_size(s, rect.width, rect.height);
    if (!reserve(camera_, size[0], size[1]) || std::any_of(lower_.begin(), lower_.end(), [&](const LowerCamera& l) {
            return !reserve(l.camera, l.rect.width, l.rect.height);
        })) {
        gather_refused_ = true;
        gather_gate_ = "allocation refused";
        gather_.reset();
        core::emit(core::Severity::Error, "renderer", "final gather: camera allocation failed, using cell light for every camera");
    }
}

void Renderer::prepare_gather(const RenderSettings& s) {
    gather_result_ = kMissing;
    stats_.final_gather = FinalGather::Off;
    stats_.gi_history_used = false;
    stats_.gi_trace_width = stats_.gi_trace_height = 0;
    stats_.gi_gpu_bytes = stats_.gi_trace_texels = stats_.gi_rays = 0;
    auto& reason = stats_.final_gather_reason;
    reason = "off";
    if (capturing_ || planar_clip_ || camera_.camera.target_texture.id != 0) { reason = "capture"; return; }
    if (s.final_gather == FinalGather::Off) return;
    if (camera_bare_) { reason = "nothing to draw"; return; }
    if (!dynamic_gi_on(s)) { reason = "dynamic GI off"; return; }
    if (!scene_clipmap_ || scene_clipmap_->tier() == SceneClipmapTier::Off || s.gi_bounce == GiBounce::Off) { reason = "no cell lighting"; return; }
    if (!s.depth_normals_prepass) { reason = "prepass off"; return; }
    if (s.debug_view != 0 && (s.debug_view < 42 || s.debug_view > 44)) { reason = "diagnostic view"; return; }
    if (!gather_gate_.empty()) { reason = gather_gate_; return; }
    if (!gather_ || !scene_clipmap_->has_light_field()) { reason = "no cell lighting"; return; }
    auto& g = *gather_;
    const auto it = g.cameras.find(camera_.entity);
    if (it == g.cameras.end() || it->second.width != s.width || it->second.height != s.height) { reason = "camera size"; return; }
    auto& c = it->second;
    const bool high = s.final_gather == FinalGather::High;
    g.active = &c;
    if (!reference_frame_ && (c.world != frame_world_->id() || frame_cut_ || c.frame + 1u != g.screen_frame || c.epoch != camera_.camera.history_epoch || scene_clipmap_->starts_over())) {
        c.phase = 0;
        c.expires = {};
    }
    c.epoch = camera_.camera.history_epoch;
    // its mean keeps its first frame for long, so it starts once the cells around the camera answer in full
    if (c.phase == 0 && !scene_clipmap_->answers()) { reason = "the first level loads"; return; }
    c.world = frame_world_->id();
    c.frame = g.screen_frame;
    gather_result_ = device_.bindless_index(c.result.handle);
    stats_.final_gather = s.final_gather;
    reason = "screen";
    stats_.gi_trace_width = c.history[0].w;
    stats_.gi_trace_height = c.history[0].h;
    stats_.gi_trace_texels = static_cast<std::uint64_t>(stats_.gi_trace_width) * stats_.gi_trace_height;
    stats_.gi_gpu_bytes = c.bytes + stats_.gi_trace_texels * 24;
    stats_.gi_rays = stats_.gi_trace_texels * (high || (measure_ray_ && s.debug_view == 42) ? 1u : 2u);
    stats_.gi_history_used = c.phase != 0 && s.final_gather_temporal;
}

void Renderer::gather_passes(rg::Graph& graph, const RenderSettings& s) {
    JAGE_PROFILE_ZONE("renderer.final_gather", "renderer");
    auto& g = *gather_;
    auto& c = *g.active;
    if (!frame_pyramid_.buffer.valid()) {
        stats_.final_gather = FinalGather::Off;
        stats_.final_gather_reason = "no depth pyramid";
        return;
    }
    const auto w = c.history[0].w, h = c.history[0].h;
    const bool high = s.final_gather == FinalGather::High;
    auto transient = [&](std::string_view name, bool storage) {
        r::TextureDesc d;
        d.name = name;
        d.width = w;
        d.height = h;
        d.format = kFormat;
        d.usage = kUsage | (storage ? r::TextureUsage::Storage : r::TextureUsage::RenderTarget);
        return graph.create_texture(d);
    };
    g.raw = transient("gi-trace", true);
    rg::PassDesc trace;
    trace.name = "gi-trace";
    const auto cm = scene_clipmap_->trace_input(*this, graph, trace.reads);
    const auto depth = prepass_depth_, normals = prepass_normals_, ao = ssao_texture_;
    const auto pyramid = frame_pyramid_.buffer;
    JageParams p{};
    p.size = {s.width, s.height, w, h};
    p.grid = {high ? 2u : 4u, c.phase, lod_blue_noise_index_, (stats_.gi_history_used ? 1u : 0u) | (measure_ray_ && s.debug_view == 42 ? 2u : 0u)};
    p.eye = {camera_.world.m[12], camera_.world.m[13], camera_.world.m[14], camera_.camera.far_plane};
    p.anchor = {static_cast<float>(static_cast<double>(render_origin_.x) - cm.anchor[0]), static_cast<float>(static_cast<double>(render_origin_.y) - cm.anchor[1]),
                static_cast<float>(static_cast<double>(render_origin_.z) - cm.anchor[2]), camera_.camera.near_plane};
    const int col = camera_.camera.orthographic ? 3 : 2;
    p.projection = {raster_projection_.at(0, 0), raster_projection_.at(1, 1), raster_projection_.at(0, col), raster_projection_.at(1, col)};
    p.trace = {s.final_gather_distance, s.final_gather_thickness, camera_.camera.orthographic ? 1.0f : 0.0f, high ? 64.0f : 96.0f};
    p.exposure = {frame_pre_exposure_, c.exposure, c.far_plane, high ? 6.0f : 12.0f};
    p.world = camera_.world;
    p.view_projection = raster_projection_ * frame_view_;
    p.previous = c.previous;
    for (int i = 0; i < 4; ++i) {
        p.previous.at(i, 3) += p.previous.at(i, 0) * (render_origin_.x - c.origin.x) +
            p.previous.at(i, 1) * (render_origin_.y - c.origin.y) + p.previous.at(i, 2) * (render_origin_.z - c.origin.z);
    }
    const auto& stats = scene_clipmap_->stats();
    for (std::size_t i = 0; i < 4; ++i) {
        if (i < stats.event_bound_count) {
            c.events[i] = stats.event_bounds[i];
            c.expires[i] = g.screen_frame + (high ? 24u : 32u);
        }
        if (c.expires[i] && g.screen_frame <= c.expires[i]) {
            const auto& e = c.events[i];
            p.events[i] = {static_cast<float>(e[0] - static_cast<double>(render_origin_.x)), static_cast<float>(e[1] - static_cast<double>(render_origin_.y)),
                           static_cast<float>(e[2] - static_cast<double>(render_origin_.z)), static_cast<float>(e[3])};
        }
    }
    for (std::size_t i = 0; i < 16; ++i) {
        double sn = 0, cs = 1;
        core::detmath::sincos(static_cast<double>(i) * 0.392699081698724, sn, cs);
        p.rotations[i] = {static_cast<float>(cs), static_cast<float>(sn), 0, 0};
    }
    p.pyramid = depth_pyramid_info(frame_pyramid_.layout);
    for (std::uint32_t i = 0; i < c.mips; ++i) {
        c.lit[i].import(graph, "gi-lit");
        p.lit[i] = device_.bindless_index(c.lit[i].handle);
        if (c.phase) trace.reads.emplace_back(c.lit[i].id, rg::Access::ShaderRead);
    }
    const auto dst = c.phase & 1u, src = 1u - dst;
    c.guide[dst].import(graph, "gi-guide");
    p.guide = {kMissing, c.guide[0].w, c.guide[0].h, 0};
    if (c.phase) {
        c.guide[src].import(graph, "gi-guide-prev");
        trace.reads.emplace_back(c.guide[src].id, rg::Access::ShaderRead);
        p.guide[0] = device_.bindless_index(c.guide[src].handle);
    }
    trace.writes.emplace_back(c.guide[dst].id, rg::Access::ShaderWrite);
    p.shift = {static_cast<float>(c.origin.x - render_origin_.x) + static_cast<float>(c.eye.x), static_cast<float>(c.origin.y - render_origin_.y) + static_cast<float>(c.eye.y),
               static_cast<float>(c.origin.z - render_origin_.z) + static_cast<float>(c.eye.z), 0};  // the last frame's eye, from this frame's origin
    const auto params = frame_constants(graph, {reinterpret_cast<const std::uint8_t*>(&p), sizeof p}, "gi-params");
    g.params = params;
    trace.reads.emplace_back(params, rg::Access::ShaderRead);
    trace.reads.emplace_back(pyramid, rg::Access::ShaderRead);
    trace.reads.emplace_back(depth, rg::Access::ShaderRead);
    trace.reads.emplace_back(normals, rg::Access::ShaderRead);
    trace.writes.emplace_back(g.raw, rg::Access::ShaderWrite);
    trace.execute = [k = &g.trace, params, cm, pyramid, depth, normals, raw = g.raw, guide = c.guide[dst].id, w, h](rg::PassContext& ctx) {
        k->bind(ctx, params, raw);
        const auto& code = k->shader;
        ctx.list.set_parameter_texture(r::BindingKind::StorageTexture, code.slot("gGuide"), ctx.texture(guide), {});
        ctx.list.set_parameter_buffer(r::BindingKind::ConstantBuffer, code.slot("gFrame"), ctx.buffer(cm.frame), 0);
        ctx.list.set_parameter_buffer(r::BindingKind::StorageBuffer, code.slot("gBoxes"), cm.boxes, 0);
        ctx.list.set_parameter_buffer(r::BindingKind::StorageBuffer, code.slot("gDepthPyramid"), ctx.buffer(pyramid), 0);
        ctx.list.set_parameter_texture(r::BindingKind::Texture, code.slot("gSdf"), ctx.texture(cm.sdf), {});
        ctx.list.set_parameter_texture(r::BindingKind::Texture, code.slot("gAttr"), ctx.texture(cm.attr), {});
        ctx.list.set_parameter_texture(r::BindingKind::Texture, code.slot("gDepth"), ctx.texture(depth), {});
        ctx.list.set_parameter_texture(r::BindingKind::Texture, code.slot("gNormals"), ctx.texture(normals), {});
        dispatch(ctx, {}, w, h);
    };
    (void)graph.add_pass(std::move(trace));

    c.history[dst].import(graph, "gi-history");
    c.moments[dst].import(graph, "gi-moments");
    const auto hist = c.history[dst].id, moments = c.moments[dst].id;
    g.length = moments;
    rg::PassDesc temporal;
    temporal.name = "gi-temporal";
    rg::TextureId prev, old;
    if (stats_.gi_history_used) {
        c.history[src].import(graph, "gi-history-prev");
        c.moments[src].import(graph, "gi-moments-prev");
        prev = c.history[src].id;
        old = c.moments[src].id;
    }
    temporal.reads.emplace_back(params, rg::Access::ShaderRead);
    for (const auto id : {g.raw, depth, normals, prev, old}) if (id.valid()) temporal.reads.emplace_back(id, rg::Access::ShaderRead);
    temporal.writes.emplace_back(hist, rg::Access::ShaderWrite);
    temporal.writes.emplace_back(moments, rg::Access::ShaderWrite);
    temporal.execute = [this, k = &g.temporal, params, hist, moments, raw = g.raw, prev, old, depth, normals, w, h](rg::PassContext& ctx) {
        k->bind(ctx, params, hist);
        ctx.list.set_parameter_texture(r::BindingKind::StorageTexture, k->shader.slot("gMoments"), ctx.texture(moments), {});
        auto index = [&](rg::TextureId id) { return id.valid() ? device_.bindless_index(ctx.texture(id)) : kMissing; };
        dispatch(ctx, {index(raw), index(prev), index(old), index(depth), index(normals), 0, 0, 0}, w, h);
    };
    (void)graph.add_pass(std::move(temporal));
    // strides 5, 2 and 1: the wide pass first, so the narrow ones close the holes of its pattern
    constexpr std::uint32_t kFirst = 256u;
    rg::TextureId filtered = hist;
    for (const auto& [name, mode] : {std::pair{"gi-spatial-0", kFirst | 5u}, std::pair{"gi-spatial-1", 2u}, std::pair{"gi-spatial-2", 1u}}) {
        const auto out = transient(name, false);
        const bool shade = mode >= kFirst && ao.valid();
        add_fullscreen_pass(graph, name, g.spatial, {filtered, moments, depth, normals, shade ? ao : rg::TextureId{}}, out, w, h, push_words(mode, shade), params);
        filtered = out;
    }
    c.result.import(graph, "gi-result");
    add_fullscreen_pass(graph, "gi-upsample", g.upsample, {filtered, ao, depth, normals}, c.result.id, s.width, s.height, push_words(ao.valid() ? 1u : 0u), params);
    procedural_reads_.emplace_back(c.result.id, rg::Access::ShaderRead);
    scene_reads_.emplace_back(c.result.id, rg::Access::ShaderRead);
    if (!reference_frame_) {
        ++c.phase;
        c.previous = p.view_projection;
        c.origin = render_origin_;
        c.eye = {p.eye[0], p.eye[1], p.eye[2]};
        c.exposure = frame_pre_exposure_;
        c.far_plane = camera_.camera.far_plane;
    }
    core::counter("gi-trace-texels", "renderer", static_cast<std::int64_t>(stats_.gi_trace_texels));
    core::counter("gi-rays", "renderer", static_cast<std::int64_t>(stats_.gi_rays));
    core::counter("gi-history-used", "renderer", stats_.gi_history_used ? 1 : 0);
    core::counter("gi-gpu-bytes", "renderer", static_cast<std::int64_t>(stats_.gi_gpu_bytes));
}

void Renderer::gather_capture(rg::Graph& graph, rg::TextureId color) {
    if (stats_.final_gather == FinalGather::Off || reference_frame_) return;
    auto& g = *gather_;
    const auto& c = *g.active;
    constexpr std::string_view names[] = {"gi-capture", "gi-capture-1", "gi-capture-2", "gi-capture-3"};
    for (std::uint32_t i = 0; i < c.mips; ++i) {
        const auto src = i == 0 ? color : c.lit[i - 1].id;
        const auto& dst = c.lit[i];
        rg::PassDesc pass;
        pass.name = names[i];
        pass.reads.emplace_back(src, rg::Access::ShaderRead);
        pass.reads.emplace_back(g.params, rg::Access::ShaderRead);
        if (i == 0) {
            pass.reads.emplace_back(prepass_depth_, rg::Access::ShaderRead);
            pass.reads.emplace_back(prepass_normals_, rg::Access::ShaderRead);
            pass.reads.insert(pass.reads.end(), scene_reads_.begin(), scene_reads_.end());  // the fog's shafts and lamps
        }
        pass.writes.emplace_back(dst.id, rg::Access::ShaderWrite);
        pass.execute = [k = i == 0 ? &g.capture : &g.reduce, params = g.params, cam = camera_buffer_, src, i, dst,
                        depth = prepass_depth_, normals = prepass_normals_](rg::PassContext& ctx) {
            k->bind(ctx, params, dst.id);
            ctx.list.set_parameter_texture(r::BindingKind::Texture, k->shader.slot("gSource"), ctx.texture(src), {});
            if (i == 0) {
                ctx.list.set_parameter_texture(r::BindingKind::Texture, k->shader.slot("gDepth"), ctx.texture(depth), {});
                ctx.list.set_parameter_texture(r::BindingKind::Texture, k->shader.slot("gNormals"), ctx.texture(normals), {});
                ctx.list.set_parameter_buffer(r::BindingKind::ConstantBuffer, k->shader.slot("gCamera"), cam, 0);
            }
            dispatch(ctx, {dst.w, dst.h, i, 0, 0, 0, 0, 0}, dst.w, dst.h);
        };
        (void)graph.add_pass(std::move(pass));
    }
}

void Renderer::gather_view(rg::Graph& graph, rg::TextureId color, const RenderSettings& s) {
    if (stats_.final_gather == FinalGather::Off) return;
    auto& g = *gather_;
    add_fullscreen_pass(graph, "gi-view", g.overlay, {g.active->result.id, g.raw, g.length, {}}, color, s.width, s.height, push_words(s.debug_view), g.params);
}
}  // namespace jage::renderer
