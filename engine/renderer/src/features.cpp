// source: own, manual 15 "Renderer features"

// Renderer features: URP's injection points, Copy Color, full-screen programs and the Full Screen Pass feature.
#include <algorithm>
#include <cstring>
#include <iterator>

#include "jage/core/diagnostics.hpp"
#include "jage/platform/file.hpp"
#include "jage/renderer/renderer.hpp"
#include "shader_internal.hpp"

namespace jage::renderer {
namespace r = rhi;
namespace rg = rendergraph;

namespace {
struct EventName { RenderPassEvent e; std::string_view name; };
constexpr EventName kEvents[] = {
    {RenderPassEvent::BeforeRendering, "BeforeRendering"}, {RenderPassEvent::BeforeRenderingShadows, "BeforeRenderingShadows"}, {RenderPassEvent::AfterRenderingShadows, "AfterRenderingShadows"},
    {RenderPassEvent::BeforeRenderingPrePasses, "BeforeRenderingPrePasses"}, {RenderPassEvent::AfterRenderingPrePasses, "AfterRenderingPrePasses"}, {RenderPassEvent::BeforeRenderingOpaques, "BeforeRenderingOpaques"},
    {RenderPassEvent::AfterRenderingOpaques, "AfterRenderingOpaques"}, {RenderPassEvent::BeforeRenderingSkybox, "BeforeRenderingSkybox"}, {RenderPassEvent::AfterRenderingSkybox, "AfterRenderingSkybox"},
    {RenderPassEvent::BeforeRenderingTransparents, "BeforeRenderingTransparents"}, {RenderPassEvent::AfterRenderingTransparents, "AfterRenderingTransparents"},
    {RenderPassEvent::BeforeRenderingPostProcessing, "BeforeRenderingPostProcessing"}, {RenderPassEvent::AfterReconstruction, "AfterReconstruction"},
    {RenderPassEvent::AfterRenderingPostProcessing, "AfterRenderingPostProcessing"}, {RenderPassEvent::AfterRendering, "AfterRendering"}};
}  // namespace

std::string_view render_pass_event_name(RenderPassEvent e) noexcept { for (const EventName& n : kEvents) if (n.e == e) return n.name; return "BeforeRendering"; }
bool render_pass_event_from_name(std::string_view name, RenderPassEvent& out) noexcept {
    for (const EventName& n : kEvents) if (n.name == name) { out = n.e; return true; }
    // the events of a deferred renderer land where Forward+ has the matching point
    if (name == "BeforeRenderingGbuffer" || name == "AfterRenderingGbuffer" || name == "BeforeRenderingDeferredLights" || name == "AfterRenderingDeferredLights") { out = RenderPassEvent::AfterRenderingPrePasses; return true; }
    return false;
}

// The vertex stage is the file's own vsMain only when it declares one; asking blind misses the shader cache.
std::string_view fullscreen_vertex_file(std::string_view file JAGE_LIFETIMEBOUND) { return shaders::declares_entry(renderer_shader_path(file), "vsMain") ? file : std::string_view("fullscreen_vs.slang"); }

namespace {
// both stages, the parameter slots and the pipeline's description into `p`, which stays empty when a stage does not compile
bool build_post_program(Renderer::PostProgram& p, r::Device& dev, std::string_view file, std::string_view entry, const std::vector<std::string>& defines, std::span<const r::Format> formats, std::uint32_t samples, Renderer::Blend blend, std::string& error, std::source_location where) {
    auto vs = std::make_unique<Renderer::Shader>(), fs = std::make_unique<Renderer::Shader>();
    if (!build_shader(dev, fullscreen_vertex_file(file), "vsMain", r::ShaderStage::Vertex, defines, *vs, error, where)) return false;
    if (!build_shader(dev, file, entry, r::ShaderStage::Fragment, defines, *fs, error, where)) return false;
    p.vs = std::move(vs); p.fs = std::move(fs);
    p.slot_grading = p.fs->slot("gParams");
    if (p.slot_grading == r::kNoParameterSlot) p.slot_grading = p.fs->slot("gFeatureParams");
    p.slot_curves = p.fs->slot("gCurves");
    if (p.slot_curves == r::kNoParameterSlot) p.slot_curves = p.fs->slot("gDepthPyramid");
    r::GraphicsPipelineDesc pd;
    pd.vertex = p.vs->object.get(); pd.fragment = p.fs->object.get();
    pd.raster.cull = r::CullMode::None;
    pd.color_count = static_cast<std::uint32_t>(formats.size());
    for (std::size_t i = 0; i < formats.size(); ++i) pd.color_formats[i] = formats[i];
    pd.depth_format = r::Format::Unknown;
    pd.samples = samples;
    if (blend == Renderer::Blend::Alpha) { pd.blend[0].enabled = true; pd.blend[0].src_color = r::BlendFactor::SrcAlpha; pd.blend[0].dst_color = r::BlendFactor::OneMinusSrcAlpha; pd.blend[0].src_alpha = r::BlendFactor::One; pd.blend[0].dst_alpha = r::BlendFactor::OneMinusSrcAlpha; }
    if (blend == Renderer::Blend::Premultiplied) { pd.blend[0].enabled = true; pd.blend[0].src_color = r::BlendFactor::One; pd.blend[0].dst_color = r::BlendFactor::OneMinusSrcAlpha; pd.blend[0].src_alpha = r::BlendFactor::One; pd.blend[0].dst_alpha = r::BlendFactor::OneMinusSrcAlpha; }
    if (blend == Renderer::Blend::MultiplyBySourceAlpha) { pd.blend[0].enabled = true; pd.blend[0].src_color = r::BlendFactor::One; pd.blend[0].dst_color = r::BlendFactor::SrcAlpha; pd.blend[0].src_alpha = r::BlendFactor::Zero; pd.blend[0].dst_alpha = r::BlendFactor::One; }
    if (blend == Renderer::Blend::AlphaOver) { pd.blend[0].enabled = true; pd.blend[0].src_color = r::BlendFactor::Zero; pd.blend[0].dst_color = r::BlendFactor::One; pd.blend[0].src_alpha = r::BlendFactor::One; pd.blend[0].dst_alpha = r::BlendFactor::OneMinusSrcAlpha; pd.blend[0].write_mask = 8; }
    const std::string pname = "fullscreen-" + std::string(entry);
    pd.name = pname;
    p.lazy.describe(dev, pd);
    return true;
}

std::unique_ptr<Renderer::PostProgram> make_post_program_targets(r::Device& dev, std::string_view file, std::string_view entry, const std::vector<std::string>& defines, std::span<const r::Format> formats, std::uint32_t samples, Renderer::Blend blend, std::string& error, std::source_location where) {
    auto p = std::make_unique<Renderer::PostProgram>();
    return build_post_program(*p, dev, file, entry, defines, formats, samples, blend, error, where) ? std::move(p) : nullptr;
}

std::int64_t modified_ns(std::string_view file) {
    platform::FileInfo info;
    return platform::stat(renderer_shader_path(file), info) ? info.modified_ns : 0;
}
}  // namespace

std::unique_ptr<Renderer::PostProgram> make_post_program(r::Device& dev, std::string_view file, std::string_view entry, const std::vector<std::string>& defines, r::Format format, std::uint32_t samples, Renderer::Blend blend, std::string& error, std::source_location where) {
    const r::Format formats[1] = {format};
    return make_post_program_targets(dev, file, entry, defines, formats, samples, blend, error, where);
}

std::unique_ptr<Renderer::PostProgram> make_post_program(r::Device& dev, std::string_view file, std::string_view entry, r::Format format, std::uint32_t samples, Renderer::Blend blend, std::string& error, std::source_location where) {
    return make_post_program(dev, file, entry, {}, format, samples, blend, error, where);
}

rhi::PipelineHandle Renderer::pipeline_of(const PostProgram& program) { return program.pipeline(); }
bool Renderer::programs_off_frame() const { return pipeline_maker_ != nullptr && !capture_waits() && !census_running_ && r::lazy_pipelines_off_frame(device_); }
bool Renderer::finishes_stages() const { return !programs_off_frame() && (pipeline_maker_ == nullptr || capture_waits() || census_running_ || !r::leaves_lazy_line(device_)); }
bool Renderer::program_ready_off_frame(const PostProgram& program) const {
    if (program.stages.pending() && finishes_stages()) program.stages.finish();
    return capture_waits() ? program.fs != nullptr : program.ready_off_frame();
}

void Renderer::post_program_failed(std::string_view file, std::string_view entry, const std::string& error) {
    {
        std::lock_guard lock(post_errors_mutex_);
        if (!post_errors_.emplace(file, entry).second) return;
    }
    core::emit(core::Severity::Error, "renderer", "the full-screen program " + std::string(entry) + " of " + std::string(file) + " was not made, the frames go on without what it draws: " + error);
}

bool Renderer::failed_post_programs() const {
    std::lock_guard lock(post_errors_mutex_);
    return !post_errors_.empty();
}

Renderer::PostProgram* Renderer::keep_post_program(const std::string& key, std::string_view file, std::string_view entry, const std::vector<std::string>& defines, std::span<const r::Format> formats, std::uint32_t samples, Blend blend, std::string& error, std::source_location where) JAGE_LIFETIMEBOUND {
    const auto found = post_programs_.find(key);
    PostProgram* p = found != post_programs_.end() ? found->second.get() : nullptr;
    if (p != nullptr) {
        if (p->stages.pending() && finishes_stages()) p->stages.finish();
        if (p->stages.pending() || p->fs != nullptr) return p;
        error = p->error;
        if (!shaders::compiler_available() || modified_ns(file) == p->source_ns) return nullptr;
        p->stages.reset();  // the file was saved since the build that failed: made again
    } else {
        if (const auto lacked = missing_post_programs_.find(key); lacked != missing_post_programs_.end()) { error = lacked->second; return nullptr; }
        if (!programs_off_frame()) {
            std::unique_ptr<PostProgram> made = make_post_program_targets(device_, file, entry, defines, formats, samples, blend, error, where);
            if (made != nullptr) return (post_programs_[key] = std::move(made)).get();
            post_program_failed(file, entry, error);
            // without the compiler no later frame can answer differently: the caller's pass stays out, and the sources are not scanned again
            if (!shaders::compiler_available()) missing_post_programs_.emplace(key, error);
            return nullptr;
        }
        p = (post_programs_[key] = std::make_unique<PostProgram>()).get();
    }
    // the worker writes into this program alone, which stays at its place until destroy_post; the map is the frame's
    (void)p->stages.ready(device_, [this, p, file = std::string(file), entry = std::string(entry), defines, formats = std::vector<r::Format>(formats.begin(), formats.end()), samples, blend, where] {
        p->error.clear();
        p->source_ns = modified_ns(file);
        if (!build_post_program(*p, device_, file, entry, defines, formats, samples, blend, p->error, where))
            post_program_failed(file, entry, p->error);
    });
    if (!programs_off_frame()) p->stages.finish();
    if (p->stages.pending() || p->fs != nullptr) return p;
    error = p->error;
    return nullptr;
}

Renderer::PostProgram* Renderer::fullscreen_program_defined(std::string_view shader_path, std::string_view fragment_entry, const std::vector<std::string>& defines, r::Format format, std::uint32_t samples, Blend blend, std::string& error, std::source_location where) JAGE_LIFETIMEBOUND {
    std::string key = std::string(shader_path) + "|" + std::string(fragment_entry) + "|" + std::to_string(static_cast<int>(format)) + "|" + std::to_string(samples) + "|" + std::to_string(static_cast<int>(blend));
    for (const std::string& d : defines) { key += "|D:"; key += d; }
    const r::Format formats[1] = {format};
    return keep_post_program(key, shader_path, fragment_entry, defines, formats, samples, blend, error, where);
}

Renderer::PostProgram* Renderer::fullscreen_program(std::string_view shader_path, std::string_view fragment_entry, r::Format format, std::uint32_t samples, Blend blend, std::string& error, std::source_location where) JAGE_LIFETIMEBOUND {
    return fullscreen_program_defined(shader_path, fragment_entry, {}, format, samples, blend, error, where);
}

Renderer::PostProgram* Renderer::fullscreen_program_pair(std::string_view shader_path, std::string_view fragment_entry, r::Format first, r::Format second, std::string& error, std::source_location where) JAGE_LIFETIMEBOUND {
    const std::string key = std::string(shader_path) + "|" + std::string(fragment_entry) + "|" + std::to_string(static_cast<int>(first)) + "+" + std::to_string(static_cast<int>(second));
    const r::Format formats[2] = {first, second};
    return keep_post_program(key, shader_path, fragment_entry, {}, formats, 1, Blend::None, error, where);
}

void Renderer::add_fullscreen_pass(rg::Graph& graph, std::string name, PostProgram* program, std::vector<rg::TextureId> inputs, rg::TextureId output, std::uint32_t width, std::uint32_t height, PostPushBuilder build, rg::BufferId params, bool load, rg::BufferId storage, bool clear) {
    add_fullscreen_pass_to(graph, std::move(name), program, std::move(inputs), {output}, width, height, std::move(build), params, load, storage, clear);
}

void Renderer::add_fullscreen_pass_pair(rg::Graph& graph, std::string name, PostProgram* program, std::vector<rg::TextureId> inputs, rg::TextureId output, rg::TextureId second, std::uint32_t width, std::uint32_t height, PostPushBuilder build, rg::BufferId params) {
    add_fullscreen_pass_to(graph, std::move(name), program, std::move(inputs), {output, second}, width, height, std::move(build), params, false, {}, false);
}

void Renderer::add_fullscreen_pass_to(rg::Graph& graph, std::string name, PostProgram* program, std::vector<rg::TextureId> inputs, std::vector<rg::TextureId> outputs, std::uint32_t width, std::uint32_t height, PostPushBuilder build, rg::BufferId params, bool load, rg::BufferId storage, bool clear) {
    post_pass_names_.push_back(std::move(name));
    rg::PassDesc p;
    p.name = post_pass_names_.back();
    for (const rg::TextureId output : outputs) {
        rg::PassAttachment a;
        a.texture = output;
        a.load = clear ? r::LoadOp::Clear : load ? r::LoadOp::Load : r::LoadOp::DontCare;
        a.clear[3] = 0.0f;
        a.store = r::StoreOp::Store;
        p.colors.push_back(a);
    }
    for (const rg::TextureId t : inputs) if (t.valid()) p.reads.push_back(rg::ResourceUse{t, rg::Access::ShaderRead});
    if (params.valid()) p.reads.push_back(rg::ResourceUse{params, rg::Access::ShaderRead});
    if (storage.valid()) p.reads.push_back(rg::ResourceUse{storage, rg::Access::ShaderRead});
    const PostProgram* prog = program;
    p.execute = [this, prog, inputs, width, height, build, params, storage](rg::PassContext& ctx) {
        const r::PipelineHandle pipeline = prog->pipeline();
        if (!pipeline.valid()) return;
        ctx.list.set_viewport(r::Viewport{0, 0, static_cast<float>(width), static_cast<float>(height), 0, 1});
        ctx.list.set_scissor(r::Rect{0, 0, width, height});
        ctx.list.set_pipeline(pipeline);
        if (params.valid()) ctx.list.set_parameter_buffer(r::BindingKind::ConstantBuffer, prog->slot_grading, ctx.buffer(params), 0);
        if (storage.valid()) ctx.list.set_parameter_buffer(r::BindingKind::StorageBuffer, prog->slot_curves, ctx.buffer(storage), 0);
        std::uint32_t indices[kFullscreenInputs] = {};
        for (std::size_t i = 0; i < inputs.size() && i < kFullscreenInputs; ++i) if (inputs[i].valid()) indices[i] = device_.bindless_index(ctx.texture(inputs[i]));
        // texture slots: an input of a pool window (a store texture) is read through its alias in the draw's window
        WindowRegistry* windows = materials_ != nullptr ? materials_->window_registry().get() : nullptr;
        const std::uint32_t global = device_.capabilities().bindless_global;
        const bool placed = windows != nullptr && windows->per_set() && std::any_of(std::begin(indices), std::end(indices), [&](std::uint32_t i) { return i != r::kInvalidBindless && i >= global; });
        if (placed) {
            std::uint32_t* fields[kFullscreenInputs];
            for (std::size_t i = 0; i < kFullscreenInputs; ++i) fields[i] = &indices[i];
            ctx.list.set_bindless_window(windows->place(fields, WindowRegistry::Holder::TextureDraw), 0);
        }
        std::uint8_t push[r::kMaxPushConstantBytes] = {};
        const std::size_t size = fullscreen_push_bytes(build(indices, post_sampler_index_, push));
        ctx.list.push_constants(std::span<const std::uint8_t>(push, size));
        ctx.list.draw(3, 1, 0, 0);
        if (placed) ctx.list.set_bindless_window(0, 0);
    };
    (void)graph.add_pass(std::move(p));
}

std::uint32_t Renderer::sampler_index(bool linear, bool repeat) {
    const int key = (linear ? 1 : 0) | (repeat ? 2 : 0);
    auto it = samplers_.find(key);
    if (it == samplers_.end()) {
        r::SamplerDesc sd;
        sd.min = sd.mag = linear ? r::Filter::Linear : r::Filter::Nearest;
        sd.mip = r::Filter::Nearest;
        sd.u = sd.v = sd.w = repeat ? r::AddressMode::Repeat : r::AddressMode::ClampToEdge;
        sd.name = linear ? (repeat ? "linear-repeat" : "linear-clamp") : (repeat ? "point-repeat" : "point-clamp");
        it = samplers_.emplace(key, device_.create_sampler(sd)).first;
    }
    return device_.bindless_index(it->second);
}

rg::BufferId Renderer::frame_constants(rg::Graph& graph, std::span<const std::uint8_t> bytes, std::string_view name) {
    const r::BufferHandle b = frame_buffer(bytes, r::BufferUsage::Constant, name);
    return graph.import_buffer(b, r::ResourceState::Common, name);
}

void Renderer::add_feature(std::unique_ptr<RendererFeature> feature) {
    if (feature == nullptr) return;
    feature_insert_[feature.get()] = feature_order_++;
    features_.push_back(std::move(feature));
    sort_features();
}

void Renderer::sort_features() {
    const auto before = [this](const std::unique_ptr<RendererFeature>& a, const std::unique_ptr<RendererFeature>& b) {
        const int ea = static_cast<int>(a->event()) + a->event_offset(), eb = static_cast<int>(b->event()) + b->event_offset();
        if (ea != eb) return ea < eb;
        return feature_insert_[a.get()] < feature_insert_[b.get()];
    };
    if (!std::is_sorted(features_.begin(), features_.end(), before)) std::stable_sort(features_.begin(), features_.end(), before);
}

bool Renderer::remove_feature(std::string_view name) {
    const auto it = std::find_if(features_.begin(), features_.end(), [&](const std::unique_ptr<RendererFeature>& f) { return f->name() == name; });
    if (it == features_.end()) return false;
    feature_insert_.erase(it->get());
    features_.erase(it);
    return true;
}

// A feature at value v runs after built-in steps below v and before the first at or above it: slots are (lo, hi].
bool Renderer::has_features(int lo, int hi, std::string_view without) const noexcept {
    if (capturing_) return false;  // a reflection probe capture runs no renderer features
    for (const std::unique_ptr<RendererFeature>& f : features_) {
        const int e = static_cast<int>(f->event()) + f->event_offset();
        if (f->in_picture() && e > lo && e <= hi && (without.empty() || f->name() != without)) return true;
    }
    return false;
}

void Renderer::run_features(FeatureFrame& frame, int lo, int hi) {
    if (capturing_) return;
    for (const std::unique_ptr<RendererFeature>& f : features_) {
        const int e = static_cast<int>(f->event()) + f->event_offset();
        if (!f->in_picture() || e <= lo || e > hi) continue;
        frame.event = f->event();
        f->record(frame);
        ++stats_.feature_passes;
    }
}

PassTargets Renderer::transparent_targets(std::uint32_t samples, std::uint8_t form, bool ldr) const {
    PassTargets t;
    t.samples = samples;
    t.count = form == kFormMotion ? 3u : form == kFormDepth ? 2u : 1u;
    t.colors[0] = ldr ? rhi::Format::RGBA8Srgb : rhi::Format::RGBA16Float;
    if (form == kFormMotion) { t.colors[1] = motion_format(samples); t.colors[2] = rhi::Format::R32Float; }
    if (form == kFormDepth) t.colors[1] = rhi::Format::R32Float;
    t.depth = scene_depth_format();
    return t;
}

std::vector<PassDraw> Renderer::run_features_over_water(FeatureFrame& frame, const std::vector<RendererFeature*>& features) {
    std::vector<PassDraw> draws;
    if (capturing_) return draws;
    for (RendererFeature* f : features) {
        frame.event = f->event();
        if (PassDraw d = f->record_over_water(frame); d.draw) draws.push_back(std::move(d));
    }
    return draws;
}

rg::TextureId Renderer::copy_color(FeatureFrame& frame, std::string_view name) {
    r::TextureDesc td;
    td.width = frame.width; td.height = frame.height;
    td.format = frame_scene_hdr_ ? r::Format::RGBA16Float : r::Format::RGBA8Srgb;
    td.usage = r::TextureUsage::RenderTarget | r::TextureUsage::Sampled | r::TextureUsage::Bindless | r::TextureUsage::CopyDest;
    td.name = name;
    const rg::TextureId copy = frame.graph.create_texture(td);
    post_pass_names_.emplace_back(name);
    rg::PassDesc p;
    p.name = post_pass_names_.back();
    if (frame.samples > 1) {
        // an empty render pass whose colour attachment resolves into the copy
        rg::PassAttachment a;
        a.texture = frame.color;
        a.resolve = copy;
        a.load = r::LoadOp::Load;
        a.store = r::StoreOp::Store;
        p.colors = {a};
        p.resolve_only = true;
        p.execute = [](rg::PassContext&) {};
    } else {
        p.queue = r::QueueType::Copy;
        p.reads = {rg::ResourceUse{frame.color, rg::Access::CopySource}};
        p.writes = {rg::ResourceUse{copy, rg::Access::CopyDest}};
        const rg::TextureId src = frame.color;
        p.execute = [src, copy](rg::PassContext& ctx) { r::TextureRegion all; ctx.list.copy_texture(ctx.texture(src), all, ctx.texture(copy), all); };
    }
    (void)frame.graph.add_pass(std::move(p));
    return copy;
}

namespace {
constexpr std::string_view kReactiveShader = "temporal_reactive.slang";
}  // namespace

// between the opaques' clear of the motion target and the resolve's read of it
bool FullscreenFeature::lays_reactive() const noexcept {
    const int at = static_cast<int>(desc_.event) + desc_.offset;
    return desc_.reactive > 0.0f && at > static_cast<int>(RenderPassEvent::BeforeRenderingOpaques) && at <= static_cast<int>(RenderPassEvent::BeforeRenderingPostProcessing);
}

void FullscreenFeature::census(Renderer& renderer, const RenderSettings& settings, FeatureCensus&) {
    (void)renderer.ask_fullscreen(desc_.shader, desc_.entry);
    if (lays_reactive() && renderer.temporal_method(settings)) {
        (void)renderer.ask_fullscreen(kReactiveShader, "fsLay");
        if (desc_.blend) (void)renderer.ask_fullscreen("scene_copy.slang", "fsCopy");
    }
    renderer.flush_census_shaders();
    std::string error;
    const std::span<const std::uint8_t> samples = renderer.census_samples();
    const Renderer::Blend blend = desc_.blend ? Renderer::Blend::Alpha : Renderer::Blend::None;
    const r::Format fmt = renderer.scene_hdr_active(settings) ? r::Format::RGBA16Float : r::Format::RGBA8Srgb;
    if (lays_reactive() && renderer.temporal_method(settings)) {
        (void)renderer.fullscreen_program(kReactiveShader, "fsLay", Renderer::motion_format(1), 1, Renderer::Blend::AlphaOver, error);
        if (desc_.blend) {
            (void)renderer.fullscreen_program(desc_.shader, desc_.entry, fmt, 1, Renderer::Blend::None, error);
            (void)renderer.fullscreen_program("scene_copy.slang", "fsCopy", fmt, 1, Renderer::Blend::Alpha, error);
        }
    }
    if (samples.empty()) {
        (void)renderer.fullscreen_program(desc_.shader, desc_.entry, fmt, 1, blend, error);
    } else {
        for (const std::uint8_t s : samples) (void)renderer.fullscreen_program(desc_.shader, desc_.entry, fmt, s, blend, error);
    }
}

void FullscreenFeature::record(FeatureFrame& frame) {
    Renderer& renderer = frame.renderer;
    error_.clear();
    std::string reactive_error;
    // a blending pass with a reactive value draws into a layer, which gives its coverage
    rg::TextureId reactive = lays_reactive() ? renderer.reactive_target(frame) : rg::TextureId{};
    Renderer::PostProgram* lay = reactive.valid() ? renderer.fullscreen_program(kReactiveShader, "fsLay", Renderer::motion_format(1), 1, Renderer::Blend::AlphaOver, error_) : nullptr;
    Renderer::PostProgram* blend_layer = lay != nullptr && desc_.blend ? renderer.fullscreen_program("scene_copy.slang", "fsCopy", renderer.scene_color_format(), 1, Renderer::Blend::Alpha, error_) : nullptr;
    if (reactive.valid() && (lay == nullptr || (desc_.blend && blend_layer == nullptr))) {
        reactive_error = "full-screen pass " + desc_.name + " draws without its reactive value: " + error_;
        if (!reactive_reported_) core::emit(core::Severity::Error, "renderer", reactive_error);
        reactive_reported_ = true;
        error_.clear();
        reactive = {};
    }
    const bool layered = reactive.valid() && desc_.blend;
    Renderer::PostProgram* program = renderer.fullscreen_program(desc_.shader, desc_.entry, renderer.scene_color_format(), frame.samples, desc_.blend && !layered ? Renderer::Blend::Alpha : Renderer::Blend::None, error_);
    if (program == nullptr) return;
    bool ready = renderer.program_ready_off_frame(*program);
    if (layered) ready = renderer.program_ready_off_frame(*blend_layer) && ready;
    if (reactive.valid()) ready = renderer.program_ready_off_frame(*lay) && ready;
    if (!ready) return;
    if (error_.empty()) error_ = reactive_error;
    const rg::TextureId copy = renderer.copy_color(frame, desc_.name + " colour copy");
    float params[32];
    std::memcpy(params, desc_.params, sizeof params);
    const rg::BufferId params_id = renderer.frame_constants(frame.graph, std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t*>(params), sizeof params), desc_.name);
    const float w = static_cast<float>(frame.width), h = static_cast<float>(frame.height);
    rg::TextureId layer;
    if (layered) {
        r::TextureDesc td;
        td.width = frame.width; td.height = frame.height;
        td.format = renderer.scene_color_format();
        td.usage = r::TextureUsage::RenderTarget | r::TextureUsage::Sampled | r::TextureUsage::Bindless;
        td.name = "full-screen-pass-layer";
        layer = frame.graph.create_texture(td);
    }
    // the shader draws onto the camera colour; it reads the copy, the linear depth and the velocity
    renderer.add_fullscreen_pass(frame.graph, desc_.name, program, {copy, frame.linear_depth, frame.velocity}, layered ? layer : frame.color, frame.width, frame.height,
        [w, h](const std::uint32_t* idx, std::uint32_t sampler, std::uint8_t* out) { struct P { std::uint32_t color, depth, velocity, sampler; float size[4]; } p{idx[0], idx[1], idx[2], sampler, {w, h, 1.0f / w, 1.0f / h}}; std::memcpy(out, &p, sizeof p); return sizeof p; },
        params_id, !layered, {}, layered);
    if (layered) {
        renderer.add_fullscreen_pass(frame.graph, desc_.name + " blend", blend_layer, {layer}, frame.color, frame.width, frame.height,
            [w, h](const std::uint32_t* idx, std::uint32_t sampler, std::uint8_t* out) { struct P { std::uint32_t source, sampler; float texel[2]; float offset, pad[3]; } p{idx[0], sampler, {1.0f / w, 1.0f / h}, 0.0f, {}}; std::memcpy(out, &p, sizeof p); return sizeof p; },
            {}, true);
    }
    if (reactive.valid()) {
        const float value = std::min(desc_.reactive, 1.0f);
        renderer.add_fullscreen_pass(frame.graph, desc_.name + " reactive", lay, {layer}, reactive, frame.width, frame.height,
            [value, layered](const std::uint32_t* idx, std::uint32_t sampler, std::uint8_t* out) { struct P { std::uint32_t coverage, sampler, blended, pad; float value[4]; } p{idx[0], sampler, layered ? 1u : 0u, 0u, {value, 0.0f, 0.0f, 0.0f}}; std::memcpy(out, &p, sizeof p); return sizeof p; },
            {}, true);
    }
}

}  // namespace jage::renderer
