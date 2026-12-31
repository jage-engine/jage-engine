// source: own, manual 15 "Traced reflections"
#include "jage/renderer/reflections.hpp"

#include <algorithm>
#include <array>
#include <bit>
#include <cstring>
#include <map>
#include <utility>

#include "lit_history.hpp"
#include "jage/core/diagnostics.hpp"
#include "jage/core/profiler.hpp"
#include "jage/renderer/quality.hpp"
#include "jage/rhi/pipeline_recording.hpp"

namespace jage::renderer {
namespace r = rhi;
namespace rg = rendergraph;
namespace {
constexpr std::uint32_t kNone = 0xFFFFFFFFu;
constexpr r::Format kLightFormat = r::Format::RGBA16Float, kShapeFormat = r::Format::RG16Float;

struct ReflectionFrame { float lobe[4]; std::uint32_t steps[4], probes[4], surface[4]; };  // reflections_common.slang

std::array<std::uint32_t, 16> frame_words(const ReflectionFrame& f) noexcept { return std::bit_cast<std::array<std::uint32_t, 16>>(f); }

// what a tier spends: the screen ray's cells, the clipmap march's steps, the neighbours a texel reuses
struct ReflectionBudget { std::uint32_t divider, cells, march, reuse; };
constexpr ReflectionBudget budget_of(ReflectionsTier tier) noexcept {
    return tier == ReflectionsTier::Full ? ReflectionBudget{1, 64, 160, 4} : ReflectionBudget{2, 40, 96, 4};
}

struct RayEntries { std::string_view trace, reuse, history; };
constexpr RayEntries ray_entries(bool shared) noexcept {
    return shared ? RayEntries{"csTrace", "csReuse", "csHistory"} : RayEntries{"csTraceHalf", "csReuseHalf", "csHistoryHalf"};
}

bool reflections_capable(const r::Device& device) noexcept {
    const r::Capabilities& caps = device.capabilities();
    return caps.compute && caps.storage_textures && device.supports_format(kLightFormat, r::TextureUsage::Storage) && device.supports_format(kShapeFormat, r::TextureUsage::Storage);
}

}  // namespace

std::vector<std::uint8_t> ReplaySettings::pipelines(std::span<const std::uint8_t> built, std::span<const std::uint8_t> last) const {
    const RayEntries full = ray_entries(true), half = ray_entries(false);
    std::array<std::string_view, 7> skip;
    std::size_t n = 0;
    for (const auto& [tier, entries] : {std::pair{ReflectionsTier::Full, full}, std::pair{ReflectionsTier::Half, half}}) {
        if (tier == reflections) continue;
        skip[n++] = entries.trace;
        skip[n++] = entries.reuse;
        skip[n++] = entries.history;
    }
    if (reflections == ReflectionsTier::Off || !transparent) skip[n++] = "csTraceGlass";
    return r::merge_pipeline_lists_without(built, last, std::span(skip).first(n), "gReflect");
}

void census_reflections(Renderer& renderer, const RenderSettings& settings) {
    r::Device& dev = renderer.device();
    if (dev.capabilities().binding == r::BindingModel::TextureSlots || !reflections_capable(dev) || shaders::profile_rules(shaders::default_profile()).low_variant) return;
    const bool trace = settings.reflections != ReflectionsTier::Off;
    // An off run still packs the full shaders for the player's menu.
    const RayEntries rays = ray_entries(!trace || budget_of(settings.reflections).divider == 1);
    struct KernelName { std::string_view file, entry; bool list; };
    const KernelName kernels[] = {
        {"lit_history.slang", "csCapture", true}, {"lit_history.slang", "csReduce", true},
        {"reflections.slang", rays.trace, trace}, {"reflections_surface.slang", "csTraceGlass", trace && settings.reflections_transparent},
        {"reflections_filter.slang", rays.reuse, trace}, {"reflections_filter.slang", rays.history, trace}};
    for (const KernelName& k : kernels) (void)renderer.ask_shader(k.file, k.entry, r::ShaderStage::Compute);
    for (const char* entry : {"fsReflectionsView", "fsReflectionsFill"}) (void)renderer.ask_fullscreen("reflections_view.slang", entry);
    renderer.flush_census_shaders();
    std::string error;
    for (const KernelName& k : kernels) {
        if (!k.list) continue;
        ScreenKernel kernel;
        if (!kernel.build(dev, k.file, k.entry, error)) core::emit(core::Severity::Warning, "renderer", "reflections: " + error);
        if (kernel.pipeline.valid()) dev.destroy(kernel.pipeline);
    }
}

namespace {
struct ReflectionCamera {
    KeptTexture light[2], shape[2], glass, glass_shape;
    std::uint32_t used = 0, glass_used = 0;  // the frames that last traced, and that last drew a glossy transparent (0: none)
    void destroy(r::Device& device) { for (KeptTexture* t : {&light[0], &light[1], &shape[0], &shape[1], &glass, &glass_shape}) t->destroy(device); }
    [[nodiscard]] bool has_glass() const noexcept { return glass.width != 0; }
};
}  // namespace

struct Renderer::Reflections {
    r::Device& device;
    LitHistory lit;
    std::map<std::uint64_t, ReflectionCamera> cameras;
    SceneClipmap::BlankCells blank;  // what the trace binds where no clipmap runs
    struct Rays {
        ScreenKernel trace, reuse, history;
        r::OffFrameBuild build;
        std::string error;
        bool reported = false;
    } full, half;
    Rays& rays(std::uint32_t divider) { return divider == 1 ? full : half; }
    ScreenKernel glass;
    PostProgram* view = nullptr;
    PostProgram* fill = nullptr;
    r::OffFrameBuild glass_build;
    std::string glass_error;
    bool refused = false;
    // the frame between prepare and capture
    LitCamera* open = nullptr;
    ReflectionCamera* camera = nullptr;
    ScreenView screen;
    rg::BufferId constants;
    rg::TextureId result, shape;
    bool world = false, water = false;
    // what record_reflections bound, for the traces after it in the same graph
    const rg::Graph* graph = nullptr;
    std::uint64_t declaration = 0;
    std::vector<rg::ResourceUse> reads;
    SceneClipmap::TraceInput cells;
    ReflectionFrame frame{};

    explicit Reflections(r::Device& d) : device(d), lit(d) {}
    ~Reflections() {
        for (Rays* set : {&full, &half}) {
            set->build.wait();
            for (ScreenKernel* k : {&set->trace, &set->reuse, &set->history}) if (k->pipeline.valid()) device.destroy(k->pipeline);
        }
        glass_build.wait();
        for (auto& [id, c] : cameras) c.destroy(device);
        for (const r::TextureHandle t : blank.textures) if (t.valid()) device.destroy(t);
        if (glass.pipeline.valid()) device.destroy(glass.pipeline);
    }
    bool ready(std::uint32_t divider, bool transparent) {
        const bool lit_ready = lit.ready();
        const bool glass_ready = !transparent || glass_build.ready(device, [this] { (void)glass.build(device, "reflections_surface.slang", "csTraceGlass", glass_error); });
        Rays& set = rays(divider);
        if (!set.build.ready(device, [this, &set, divider] {
                const RayEntries entries = ray_entries(divider == 1);
                if (set.trace.build(device, "reflections.slang", entries.trace, set.error) && set.reuse.build(device, "reflections_filter.slang", entries.reuse, set.error))
                    (void)set.history.build(device, "reflections_filter.slang", entries.history, set.error);
            }) || !glass_ready) return false;
        if (set.history.pipeline.valid() && (!transparent || glass.pipeline.valid())) return lit_ready;
        if (!set.reported) core::emit(core::Severity::Warning, "renderer", "reflections: " + (set.error.empty() ? glass_error : set.error));
        set.reported = true;
        return false;
    }
};

std::string_view Renderer::reflections_refusal(const RenderSettings& s) const noexcept {
    const r::Capabilities& caps = device_.capabilities();
    if (s.low_forms || caps.binding == r::BindingModel::TextureSlots) return "the low profile compiles none";
    if (!reflections_capable(device_)) return "no compute or storage textures";
    if (depth_pyramid_uses_texture() || depth_pyramid_texture_format() == r::Format::Unknown) return "no depth pyramid buffer";
    if (!scene_hdr_active(s)) return "no HDR colour";
    return {};
}

bool Renderer::reflections_wanted(const RenderSettings& s) const noexcept { return s.reflections != ReflectionsTier::Off && s.reflections_strength > 0 && s.reflections_roughness > 0 && reflections_refusal(s).empty(); }
bool Renderer::reflections_light_field(const RenderSettings& s) const noexcept { return s.reflections_world && reflections_wanted(s); }

void Renderer::begin_reflections(const RenderSettings& s) {
    const bool wanted = reflections_wanted(s);
    if (!reflections_ && wanted) reflections_ = std::make_shared<Reflections>(device_);
    if (!reflections_) return;
    Reflections& g = *reflections_;
    g.lit.begin_frame(wanted);
    std::erase_if(g.cameras, [&](auto& item) {
        if (wanted && g.lit.frame() - item.second.used < 60u) return false;
        item.second.destroy(device_);
        return true;
    });
}

void Renderer::cut_reflections() noexcept { if (reflections_) reflections_->lit.cut(); }

void Renderer::prepare_reflections(const RenderSettings& s) {
    ReflectionStats& st = stats_.reflections;
    st = {};
    if (reflections_) { reflections_->open = nullptr; reflections_->camera = nullptr; }
    if (s.reflections == ReflectionsTier::Off || !(s.reflections_strength > 0) || !(s.reflections_roughness > 0)) return;
    if (capturing_) { st.reason = "a probe's capture"; return; }
    if (camera_.camera.target_texture.id != 0) { st.reason = "a camera with a target texture"; return; }
    if (const std::string_view refusal = reflections_refusal(s); !refusal.empty()) { st.reason = refusal; return; }
    if (!reflections_ || shader_debug_view(s) != 0) { st.reason = "a debug view"; return; }
    Reflections& g = *reflections_;
    if (g.refused) { st.reason = "the device refused the textures"; return; }
    const ReflectionBudget budget = budget_of(s.reflections);
    if (std::string error; !g.ready(budget.divider, s.reflections_transparent) || !depth_pyramid_pipelines(error)) { st.reason = "the pipelines build"; return; }
    const std::uint64_t world = frame_world_ != nullptr ? frame_world_->id() : 0;
    LitCamera* lit = g.lit.open(camera_, world, s.width, s.height, budget.divider, frame_cut_, reference_frame_);
    ReflectionCamera& c = g.cameras[camera_.entity];
    c.used = g.lit.frame();
    const std::uint32_t w = (s.width + budget.divider - 1) / budget.divider, h = (s.height + budget.divider - 1) / budget.divider;
    if (lit != nullptr && (c.light[0].width != w || c.light[0].height != h)) {
        const bool made = c.light[0].create(device_, w, h, kLightFormat, "reflections") && c.light[1].create(device_, w, h, kLightFormat, "reflections") &&
                          c.shape[0].create(device_, w, h, kShapeFormat, "reflections-shape") && c.shape[1].create(device_, w, h, kShapeFormat, "reflections-shape");
        if (!made) lit = nullptr;
    }
    if (!SceneClipmap::make_blank(device_, g.blank)) lit = nullptr;
    if (lit == nullptr) {
        core::emit(core::Severity::Warning, "renderer", "reflections: the device refused the textures; the probes and the sky alone");
        c.destroy(device_);
        g.cameras.clear();
        g.lit.clear();
        g.refused = true;
        st.reason = "the device refused the textures";
        return;
    }
    // a frame traces the transparents once the camera has drawn a glossy one, and for a second after the last
    const bool glass = s.reflections_transparent && c.glass_used != 0 && g.lit.frame() - c.glass_used < 60u;
    if (glass && (c.glass.width != w || c.glass.height != h) && !(c.glass.create(device_, w, h, kLightFormat, "reflections-glass") && c.glass_shape.create(device_, w, h, kShapeFormat, "reflections-glass-shape"))) {
        c.glass.destroy(device_); c.glass_shape.destroy(device_);
    } else if (!glass && c.has_glass()) { c.glass.destroy(device_); c.glass_shape.destroy(device_); }
    g.open = lit;
    g.camera = &c;
    g.world = s.reflections_world && scene_clipmap_ != nullptr && scene_clipmap_->has_light_field();
    st.tier = s.reflections;
    st.reason = g.world ? "screen and clipmap" : "screen";
    st.width = w; st.height = h;
    st.history = lit->phase != 0;
    st.gpu_bytes = lit->bytes() + (c.has_glass() ? 3ull : 2ull) * w * h * (8 + 4);
}

bool Renderer::glass_traced() const noexcept { return stats_.reflections.tier != ReflectionsTier::Off && reflections_->camera->has_glass(); }

void Renderer::reflection_camera_words(std::uint32_t (&out)[4], std::uint32_t (&glass)[4]) const noexcept {
    out[0] = kNone; out[1] = stats_.final_gather != FinalGather::Off ? 1u : 0u; out[2] = 0; out[3] = 1;
    glass[0] = kNone; glass[1] = glass[2] = glass[3] = 0;
    if (stats_.reflections.tier == ReflectionsTier::Off) return;
    const std::uint32_t slot = reflections_->open->phase & 1u;
    out[0] = device_.bindless_index(reflections_->camera->light[slot].handle);
    out[1] = 1;
    out[2] = device_.bindless_index(reflections_->camera->shape[slot].handle);
    out[3] = budget_of(stats_.reflections.tier).divider;
    if (!glass_traced()) return;
    glass[0] = device_.bindless_index(reflections_->camera->glass.handle);
    glass[1] = device_.bindless_index(reflections_->camera->glass_shape.handle);
}

void Renderer::record_reflections(rg::Graph& graph, const RenderSettings& s, std::span<const rg::ResourceUse> scene_reads) {
    if (stats_.reflections.tier == ReflectionsTier::Off) return;
    JAGE_PROFILE_ZONE("renderer.reflections", "renderer");
    Reflections& g = *reflections_;
    LitCamera& lit = *g.open;
    ReflectionCamera& c = *g.camera;
    const ReflectionBudget budget = budget_of(s.reflections);
    auto& rays = g.rays(budget.divider);
    const std::uint32_t w = c.light[0].width, h = c.light[0].height, dst = lit.phase & 1u;
    std::vector<rg::ResourceUse> reads(scene_reads.begin(), scene_reads.end());
    const SceneClipmap::TraceInput cells = g.world ? scene_clipmap_->trace_input(*this, graph, reads) : SceneClipmap::blank_input(*this, graph, g.blank, reads);
    ScreenView& v = g.screen;
    v = {};
    // the camera's placement as the view sees it: rigid, whatever scale its entity has
    for (int i = 0; i < 3; ++i) for (int k = 0; k < 3; ++k) v.camera.at(i, k) = frame_view_.at(k, i);
    for (int i = 0; i < 3; ++i) v.camera.at(i, 3) = camera_.world.at(i, 3);
    v.raster = raster_projection_;
    v.view_projection = raster_projection_ * frame_view_;
    v.origin = render_origin_;
    v.near_plane = camera_.camera.near_plane; v.far_plane = camera_.camera.far_plane; v.exposure = frame_pre_exposure_;
    v.anchor[0] = static_cast<float>(static_cast<double>(render_origin_.x) - cells.anchor[0]);
    v.anchor[1] = static_cast<float>(static_cast<double>(render_origin_.y) - cells.anchor[1]);
    v.anchor[2] = static_cast<float>(static_cast<double>(render_origin_.z) - cells.anchor[2]);
    v.width = w; v.height = h; v.divider = budget.divider; v.blue_noise = lod_blue_noise_index_;
    v.orthographic = camera_.camera.orthographic;
    const ScreenFrameBlock block = g.lit.block(lit, v, frame_pyramid_.layout);
    const rg::BufferId screen = frame_constants(graph, {reinterpret_cast<const std::uint8_t*>(&block), sizeof block}, "reflections-screen");
    g.constants = screen;
    ReflectionFrame f{};
    const auto& volume = post_.reflections;
    f.lobe[0] = std::clamp(s.reflections_roughness * volume.roughness.value, 0.0f, 1.0f);
    f.lobe[1] = std::clamp(s.reflections_strength * volume.strength.value, 0.0f, 1.0f);
    f.lobe[2] = s.reflections_distance; f.lobe[3] = s.reflections_thickness;
    f.steps[0] = budget.cells; f.steps[1] = g.world ? budget.march : 0u; f.steps[2] = budget.reuse; f.steps[3] = s.debug_view;
    f.probes[0] = s.reflection_probe_blending ? 1u : 0u; f.probes[1] = stats_.reflection_probes != 0 ? 1u : 0u; f.probes[2] = s.gi_bounce != GiBounce::Off ? 1u : 0u;
    const rg::BufferId frame = frame_constants(graph, {reinterpret_cast<const std::uint8_t*>(&f), sizeof f}, "reflections-frame");
    g.water = s.reflections_transparent;
    g.frame = f; g.cells = cells; g.graph = &graph; g.declaration = graph.declaration();
    if (s.reflections_transparent) for (const Bucket& b : buckets_) if (b.glass) { c.glass_used = g.lit.frame(); break; }
    const auto transient = [&](std::string_view name) {
        r::TextureDesc d;
        d.width = w; d.height = h; d.format = kLightFormat; d.name = name;
        d.usage = r::TextureUsage::Sampled | r::TextureUsage::Bindless | r::TextureUsage::Storage;
        return graph.create_texture(d);
    };
    const rg::TextureId depth = prepass_depth_, normals = prepass_normals_, raw = transient("reflections-trace"), ray = transient("reflections-ray"), reused = transient("reflections-reuse");
    const auto use = [](rg::PassDesc& p, std::initializer_list<rg::TextureId> textures) { for (const rg::TextureId t : textures) p.reads.push_back(rg::ResourceUse{t, rg::Access::ShaderRead}); };
    const auto constant_reads = [&](rg::PassDesc& p) { for (const rg::BufferId b : {screen, frame}) p.reads.push_back(rg::ResourceUse{b, rg::Access::ShaderRead}); };
    const auto bind = [this, screen, frame, depth, normals](rg::PassContext& ctx, const ScreenKernel& k) {
        ctx.list.set_pipeline(k.pipeline);
        k.constants(ctx, "gScreen", screen);
        k.constants(ctx, "gReflect", frame);
        k.constants(ctx, "gCamera", camera_buffer_);
        k.read(ctx, "gDepth", depth);
        k.read(ctx, "gNormals", normals);
    };
    rg::PassDesc t;
    t.name = "reflections-trace";
    constant_reads(t);
    use(t, {depth, normals});
    for (const rg::TextureId id : decal_reads_) use(t, {id});
    t.reads.push_back(rg::ResourceUse{frame_pyramid_.buffer, rg::Access::ShaderRead});
    if (lit.phase != 0) for (KeptTexture& mip : lit.resized() ? lit.before : lit.lit) if (mip.width != 0) use(t, {mip.import(graph, "lit-history-prev")});
    t.reads.insert(t.reads.end(), reads.begin(), reads.end());
    g.reads = t.reads;
    t.writes = {rg::ResourceUse{raw, rg::Access::ShaderWrite}, rg::ResourceUse{ray, rg::Access::ShaderWrite}};
    t.execute = [this, bind, k = &rays.trace, cells, pyramid = frame_pyramid_.buffer, raw, ray, w, h](rg::PassContext& ctx) {
        bind(ctx, *k);
        k->storage(ctx, "gDepthPyramid", ctx.buffer(pyramid));
        k->storage(ctx, "gProbes", probe_buffer_);
        k->storage(ctx, "gClusterProbes", cluster_probe_buffer_);
        k->constants(ctx, "gFrame", cells.frame);
        k->storage(ctx, "gBoxes", cells.boxes);
        k->read(ctx, "gSdf", cells.sdf);
        k->read(ctx, "gAttr", cells.attr);
        k->write(ctx, "gOut", raw);
        k->write(ctx, "gRay", ray);
        ScreenKernel::dispatch(ctx, w, h);
    };
    (void)graph.add_pass(std::move(t));
    rg::PassDesc n;
    n.name = "reflections-reuse";
    constant_reads(n);
    use(n, {depth, normals, raw, ray});
    for (const rg::TextureId id : decal_reads_) use(n, {id});
    n.writes = {rg::ResourceUse{reused, rg::Access::ShaderWrite}};
    n.execute = [bind, k = &rays.reuse, raw, ray, reused, w, h](rg::PassContext& ctx) {
        bind(ctx, *k);
        k->read(ctx, "gLight", raw);
        k->read(ctx, "gRay", ray);
        k->write(ctx, "gOut", reused);
        ScreenKernel::dispatch(ctx, w, h);
    };
    (void)graph.add_pass(std::move(n));
    const bool seen = lit.phase != 0 && !lit.resized();
    rg::TextureId old_light, old_shape;
    if (seen) { old_light = c.light[1u - dst].import(graph, "reflections-prev"); old_shape = c.shape[1u - dst].import(graph, "reflections-shape-prev"); }
    g.result = c.light[dst].import(graph, "reflections");
    g.shape = c.shape[dst].import(graph, "reflections-shape");
    rg::PassDesc p;
    p.name = "reflections-history";
    constant_reads(p);
    use(p, {depth, normals, reused, ray});
    if (seen) use(p, {old_light, old_shape});
    for (const rg::TextureId id : decal_reads_) use(p, {id});
    p.writes = {rg::ResourceUse{g.result, rg::Access::ShaderWrite}, rg::ResourceUse{g.shape, rg::Access::ShaderWrite}};
    p.side_effects = true;  // the next frame reads it
    p.execute = [this, bind, k = &rays.history, reused, ray, old_light, old_shape, result = g.result, shape = g.shape, w, h](rg::PassContext& ctx) {
        bind(ctx, *k);
        k->read(ctx, "gLight", reused);
        k->read(ctx, "gRay", ray);
        k->write(ctx, "gOut", result);
        k->write(ctx, "gShape", shape);
        const std::uint32_t push[8] = {old_light.valid() ? device_.bindless_index(ctx.texture(old_light)) : kNone, old_shape.valid() ? device_.bindless_index(ctx.texture(old_shape)) : kNone, 0, 0, 0, 0, 0, 0};
        ctx.list.push_constants({reinterpret_cast<const std::uint8_t*>(push), sizeof push});
        ScreenKernel::dispatch(ctx, w, h);
    };
    (void)graph.add_pass(std::move(p));
    for (const rg::TextureId id : {g.result, g.shape}) {
        scene_reads_.push_back(rg::ResourceUse{id, rg::Access::ShaderRead});
        procedural_reads_.push_back(rg::ResourceUse{id, rg::Access::ShaderRead});
    }
    if (glass_traced() && glass_depth_.valid()) {
        const rg::TextureId light = c.glass.import(graph, "reflections-glass"), shape = c.glass_shape.import(graph, "reflections-glass-shape");
        f.surface[0] = budget.divider; f.surface[1] = w; f.surface[2] = h; f.surface[3] = 0;
        trace_surface(graph, "reflections-glass-trace", frame_words(f), glass_depth_, glass_normals_, glass_normals_, light, shape);
        for (const rg::TextureId id : {light, shape}) {
            scene_reads_.push_back(rg::ResourceUse{id, rg::Access::ShaderRead});
            procedural_reads_.push_back(rg::ResourceUse{id, rg::Access::ShaderRead});
        }
    }
    core::counter("reflections-rays", "renderer", static_cast<std::int64_t>(w) * h);
    core::counter("reflections-gpu-bytes", "renderer", static_cast<std::int64_t>(stats_.reflections.gpu_bytes));
}

void Renderer::trace_surface(rg::Graph& graph, std::string_view name, std::span<const std::uint32_t, 16> words, rg::TextureId front, rg::TextureId normals, rg::TextureId held, rg::TextureId light, rg::TextureId shape) {
    Reflections& g = *reflections_;
    const rg::BufferId frame = frame_constants(graph, {reinterpret_cast<const std::uint8_t*>(words.data()), words.size_bytes()}, "reflections-surface");
    rg::PassDesc p;
    p.name = name;
    p.reads = g.reads;
    p.reads.push_back(rg::ResourceUse{frame, rg::Access::ShaderRead});
    for (const rg::TextureId id : {front, normals}) p.reads.push_back(rg::ResourceUse{id, rg::Access::ShaderRead});
    if (held.index != normals.index) p.reads.push_back(rg::ResourceUse{held, rg::Access::ShaderRead});
    p.writes = {rg::ResourceUse{light, rg::Access::ShaderWrite}, rg::ResourceUse{shape, rg::Access::ShaderWrite}};
    p.execute = [this, k = &g.glass, screen = g.constants, frame, depth = prepass_depth_, opaque_normals = prepass_normals_, pyramid = frame_pyramid_.buffer, cells = g.cells, front, normals, held, light, shape, w = words[13], h = words[14]](rg::PassContext& ctx) {
        ctx.list.set_pipeline(k->pipeline);
        k->constants(ctx, "gScreen", screen);
        k->constants(ctx, "gReflect", frame);
        k->constants(ctx, "gCamera", camera_buffer_);
        k->read(ctx, "gDepth", depth);
        k->read(ctx, "gNormals", opaque_normals);
        const std::uint32_t push[8] = {device_.bindless_index(ctx.texture(front)), device_.bindless_index(ctx.texture(normals)), device_.bindless_index(ctx.texture(held)), 0, 0, 0, 0, 0};
        ctx.list.push_constants({reinterpret_cast<const std::uint8_t*>(push), sizeof push});
        k->storage(ctx, "gDepthPyramid", ctx.buffer(pyramid));
        k->storage(ctx, "gProbes", probe_buffer_);
        k->storage(ctx, "gClusterProbes", cluster_probe_buffer_);
        k->constants(ctx, "gFrame", cells.frame);
        k->storage(ctx, "gBoxes", cells.boxes);
        k->read(ctx, "gSdf", cells.sdf);
        k->read(ctx, "gAttr", cells.attr);
        k->write(ctx, "gOut", light);
        k->write(ctx, "gShape", shape);
        ScreenKernel::dispatch(ctx, w, h);
    };
    (void)graph.add_pass(std::move(p));
}

bool Renderer::prepare_water_trace(const rg::Graph& graph) {
    if (stats_.reflections.tier == ReflectionsTier::Off || !reflections_->water) return false;
    Reflections& g = *reflections_;
    if (!g.world || g.graph != &graph || g.declaration != graph.declaration()) return false;
    std::string error;
    if (g.fill == nullptr) g.fill = fullscreen_program("reflections_view.slang", "fsReflectionsFill", r::Format::RGBA16Float, 1, Blend::None, error);
    if (g.fill == nullptr) { core::emit(core::Severity::Warning, "renderer", "reflections: " + error); return false; }
    return program_ready_off_frame(*g.fill);
}

void Renderer::reflect_water(rg::Graph& graph, rg::TextureId front, rg::TextureId normals, rg::TextureId held, std::uint32_t width, std::uint32_t height, std::uint32_t span) {
    if (!prepare_water_trace(graph)) return;
    Reflections& g = *reflections_;
    const auto transient = [&](std::string_view name, r::Format format) {
        r::TextureDesc d;
        d.width = width; d.height = height; d.format = format; d.name = name;
        d.usage = r::TextureUsage::Sampled | r::TextureUsage::Bindless | r::TextureUsage::Storage;
        return graph.create_texture(d);
    };
    const rg::TextureId light = transient("reflections-water", kLightFormat), shape = transient("reflections-water-shape", kShapeFormat);
    ReflectionFrame f = g.frame;
    f.surface[0] = span; f.surface[1] = width; f.surface[2] = height; f.surface[3] = 1;
    trace_surface(graph, "reflections-water-trace", frame_words(f), front, normals, held, light, shape);
    add_fullscreen_pass(graph, "reflections-water-fill", g.fill, {light}, held, width, height, [](const std::uint32_t* in, std::uint32_t, std::uint8_t* out) {
        const std::uint32_t words[8] = {in[0], 0, 0, 0, 0, 0, 0, 0};
        std::memcpy(out, words, sizeof words);
        return sizeof words;
    });
}

void Renderer::capture_lit(rg::Graph& graph, rg::TextureId color) {
    if (stats_.reflections.tier == ReflectionsTier::Off || reference_frame_) return;
    Reflections& g = *reflections_;
    g.lit.capture(graph, *g.open, g.screen, g.constants, camera_buffer_, color, prepass_depth_, prepass_normals_, scene_reads_);  // the fog's shafts and lamps
}

void Renderer::reflections_view(rg::Graph& graph, rg::TextureId color, const RenderSettings& s) {
    if (stats_.reflections.tier == ReflectionsTier::Off) return;
    Reflections& g = *reflections_;
    std::string error;
    if (g.view == nullptr) g.view = fullscreen_program("reflections_view.slang", "fsReflectionsView", r::Format::RGBA16Float, 1, Blend::None, error);
    if (g.view == nullptr) { core::emit(core::Severity::Warning, "renderer", "reflections: " + error); return; }
    if (!program_ready_off_frame(*g.view)) return;
    add_fullscreen_pass(graph, "reflections-view", g.view, {g.result, g.shape}, color, s.width, s.height, [mode = s.debug_view, divider = budget_of(s.reflections).divider, exposure = frame_pre_exposure_](const std::uint32_t* in, std::uint32_t, std::uint8_t* out) {
        std::uint32_t words[8] = {in[0], in[1], mode, divider, 0, 0, 0, 0};
        std::memcpy(&words[4], &exposure, 4);
        std::memcpy(out, words, sizeof words);
        return sizeof words;
    });
}

}  // namespace jage::renderer
