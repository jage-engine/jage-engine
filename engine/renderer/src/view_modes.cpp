// source: own, manual 15 "Debug views"

// Scene view draw modes: wireframe (a fragment's barycentric coordinates, line fill or unrolled triangles), shaded wireframe and overdraw, and the plain surfaces of a view in the making.
#include <algorithm>
#include <compare>
#include <cstdint>
#include <cstring>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <tuple>
#include <utility>
#include <vector>

#include "camera_block.hpp"
#include "jage/renderer/camera_depth.hpp"
#include "shader_internal.hpp"
#include "jage/core/diagnostics.hpp"
#include "jage/renderer/renderer.hpp"

namespace jage::renderer {
namespace r = rhi;
namespace rg = rendergraph;

namespace {
struct BaryVertex { float x, y, z, bx, by, bz; };
static_assert(sizeof(BaryVertex) == 24, "BaryVertex is 6 floats");

struct ViewModePush { std::uint32_t instance_base, water; float sea_level; std::uint32_t pad0; };
static_assert(sizeof(ViewModePush) == 16, "ViewModePush matches view_modes.slang");

struct PlainPush { std::uint32_t normals, depth, view; float beyond; float clip[4]; };
static_assert(sizeof(PlainPush) == 32, "PlainPush matches view_mode_plain.slang");

enum class ViewKind : std::uint8_t { Wire, ShadedWire, Overdraw, Plain, Count, Tested, Survivor };
constexpr std::uint32_t kNoProgram = 0xFFFFFFFFu;  // a pipeline of the mode's own vertex stage, whose variant is one of:
constexpr std::uint32_t kUnrolled = 0, kOwnMesh = 1;
// A mode's pipeline: `lines` the hardware's line fill, for the plain surfaces the depth write; `aux` their linear depth target.
struct ViewKey {
    ViewKind kind = ViewKind::Wire;
    std::uint32_t program = kNoProgram, variant = 0, cull = 0, layout = 0, samples = 1;
    r::Format color = r::Format::Unknown;
    bool flipped = false, lines = true, aux = false;
    r::Format depth = r::Format::Unknown;  // the scene target's, which turns when stencil does
    auto operator<=>(const ViewKey&) const = default;
};
using BaryMeshKey = std::tuple<std::uint32_t, std::uint32_t, std::uint32_t>;  // mesh, lod, base_vertex

r::CullMode cull_mode_of(std::uint32_t cull) noexcept {
    if (cull == 1u) return r::CullMode::Front;
    if (cull == 2u) return r::CullMode::Back;
    return r::CullMode::None;
}

// What a mode's pipelines share whichever vertex stage draws the bucket.
r::GraphicsPipelineDesc view_desc(const ViewKey& key, CameraDepth order) {
    r::GraphicsPipelineDesc pd;
    pd.color_count = 1;
    pd.color_formats[0] = key.color;
    pd.samples = key.samples;
    pd.raster.cull = cull_mode_of(key.cull);
    pd.raster.front = key.flipped ? r::FrontFace::Clockwise : r::FrontFace::CounterClockwise;
    pd.blend[0].src_alpha = r::BlendFactor::One;
    if (key.kind == ViewKind::Overdraw) {
        pd.depth_format = r::Format::Unknown;
        pd.depth.test = false;
        pd.depth.write = false;
        pd.blend[0].enabled = true;
        pd.blend[0].src_color = pd.blend[0].dst_color = pd.blend[0].dst_alpha = r::BlendFactor::One;
        pd.name = key.program == kNoProgram ? "renderer-overdraw-plain" : "renderer-overdraw";
        return pd;
    }
    const bool shaded = key.kind == ViewKind::ShadedWire, unrolled = key.program == kNoProgram && key.variant == kUnrolled;
    // against the lit frame's depth, so a surface hides the lines behind it
    pd.depth_format = key.depth;
    pd.depth.test = true;
    pd.depth.write = false;
    pd.depth.compare = order.nearer_equal();
    pd.raster.wireframe = key.lines;
    pd.raster.depth_bias = order.bias(-2.0f);
    pd.raster.slope_bias = order.bias(key.program == kNoProgram ? -2.0f : key.lines ? -1.0f : -0.5f);  // through the lit draw's own stage a fill lies on that draw's surface, a line up to half a pixel beside it
    pd.blend[0].enabled = shaded || !key.lines;
    pd.blend[0].src_color = r::BlendFactor::SrcAlpha;
    pd.blend[0].dst_color = pd.blend[0].dst_alpha = r::BlendFactor::OneMinusSrcAlpha;
    pd.name = unrolled ? (shaded ? "renderer-shaded-wireframe-bary" : "renderer-wireframe-bary") : shaded ? "renderer-shaded-wireframe" : "renderer-wireframe";
    return pd;
}

std::string_view kind_name(ViewKind k) noexcept { return k == ViewKind::Overdraw ? "overdraw" : k == ViewKind::ShadedWire ? "shaded wireframe" : k == ViewKind::Wire ? "wireframe" : "plain surfaces"; }
}  // namespace

std::string debug_view_name(std::uint32_t view) {
    static constexpr std::pair<std::uint32_t, std::string_view> kNames[] = {
        {2u, "normals"}, {kShadowCascadesDebugView, "shadow cascades"}, {9u, "ambient occlusion"}, {kMotionDebugView, "motion"}, {kUnlitDebugView, "unlit"},
        {kLightingDebugView, "lighting"}, {kRoughnessDebugView, "roughness"}, {kMetallicDebugView, "metallic"}, {kLodDebugView, "LOD level"}, {kMipDebugView, "mip level"},
        {kWireframeDebugView, "wireframe"}, {kShadedWireframeDebugView, "shaded wireframe"}, {kOverdrawDebugView, "overdraw"}, {kTexelDensityDebugView, "texel density"}};
    for (const auto& [number, name] : kNames) if (number == view) return std::string(name);
    return "debug view " + std::to_string(view);
}

struct Renderer::ViewModesState {
    bool ready = false, plain_ready = false;
    std::unique_ptr<Shader> fs_wireframe, fs_wireframe_overlay, fs_overdraw, fs_edges, fs_edges_overlay;
    std::unique_ptr<Shader> vs_mesh, vs_bary, fs_bary, fs_bary_overlay;
    std::unique_ptr<Shader> vs_plain, fs_plain, fs_plain_depth;
    std::map<ViewKey, r::PipelineHandle> pipelines;                  // an empty handle: in the making or refused
    std::map<ViewKey, std::shared_ptr<PipelineJob>> pending;
    struct BaryMesh { r::BufferHandle vb; std::uint32_t vertex_count = 0; };
    std::map<BaryMeshKey, BaryMesh> bary_meshes;
    std::uint64_t mesh_serial = 0;
    r::BufferHandle monotonic_ib;
    std::uint32_t monotonic_count = 0;
    std::unique_ptr<Shader> fs_count;
    bool count_ready = false;
    std::uint32_t count_width = 0, count_height = 0, count_pitch = 0, count_mask = 0;
    std::uint64_t count_bytes = 0;
    r::BufferHandle count_buffer;
    r::OffFrameBuild count_build;
    r::OffFrameBuild build, plain_build;  // the plain surfaces' stages alone: they stand while the others are built

    struct Ask { std::string_view file; const char* entry; r::ShaderStage stage; std::unique_ptr<Shader>* out; };
    // The stages, built off the frame while the pipeline worker runs; at once for a whole frame.
    static bool built(r::Device& device, r::OffFrameBuild& stages, bool& good, bool whole, std::vector<Ask> asks) {
        if (!stages.done() && !stages.ready(device, [&device, &good, asks = std::move(asks)] {
                std::string error;
                good = true;
                for (const Ask& a : asks) {
                    *a.out = std::make_unique<Shader>();
                    good = good && build_shader(device, a.file, a.entry, a.stage, **a.out, error);
                }
                if (!good) core::emit(core::Severity::Error, "renderer", "the draw modes' shaders failed: " + error);
            }) && whole) stages.wait();
        return stages.done() && good;
    }

    // The pipeline of `key`, asked of `make(job)` at its first use.
    template <class Make> r::PipelineHandle pipeline(Renderer& self, const ViewKey& key, const Make& make) {
        if (const auto it = pipelines.find(key); it != pipelines.end()) {
            if (const auto p = pending.find(key); p != pending.end() && self.take_made(p->second, it->second)) pending.erase(p);
            return it->second;
        }
        std::shared_ptr<PipelineJob> job;
        const r::PipelineHandle made = make(job);
        pipelines[key] = made;
        if (job != nullptr) pending[key] = std::move(job);
        return made;
    }
};

void Renderer::ViewModesStateFree::operator()(ViewModesState* s) const noexcept { delete s; }

void Renderer::destroy_view_modes() {
    if (!view_modes_) return;
    ViewModesState& v = *view_modes_;
    v.build.reset();
    v.plain_build.reset();
    v.count_build.reset();
    if (v.count_buffer.valid()) device_.destroy(v.count_buffer);
    for (auto& [k, p] : v.pipelines) if (p.valid()) device_.destroy(p);
    for (auto& [k, m] : v.bary_meshes) if (m.vb.valid()) device_.destroy(m.vb);
    if (v.monotonic_ib.valid()) device_.destroy(v.monotonic_ib);
    view_modes_.reset();
}

void Renderer::view_modes_retire_program(std::uint32_t program) {
    if (!view_modes_) return;
    ViewModesState& st = *view_modes_;
    for (auto it = st.pipelines.begin(); it != st.pipelines.end();) {
        if (it->first.program != program) { ++it; continue; }
        if (it->second.valid()) device_.destroy(it->second);
        it = st.pipelines.erase(it);
    }
    for (auto it = st.pending.begin(); it != st.pending.end();) {
        if (it->first.program != program) { ++it; continue; }
        if (it->second != nullptr) retired_jobs_.push_back(std::move(it->second));
        it = st.pending.erase(it);
    }
}

void Renderer::drain_view_mode_pending() {
    if (!view_modes_) return;
    for (auto& [k, job] : view_modes_->pending) {
        if (r::PipelineHandle made; finish_pending_job(job, made)) view_modes_->pipelines[k] = made;
        else view_modes_->pipelines.erase(k);
    }
    view_modes_->pending.clear();
}

bool Renderer::view_modes_built() {
    if (!view_modes_) view_modes_.reset(new ViewModesState);
    ViewModesState& st = *view_modes_;
    if (st.build.done()) return st.ready;
    constexpr std::string_view kFragments = "view_mode_fragments.slang", kOwn = "view_modes.slang";
    constexpr r::ShaderStage kVertex = r::ShaderStage::Vertex, kFragment = r::ShaderStage::Fragment;
    std::vector<ViewModesState::Ask> asks{{kFragments, "fsWireframe", kFragment, &st.fs_wireframe}, {kFragments, "fsWireframeOverlay", kFragment, &st.fs_wireframe_overlay}, {kFragments, "fsOverdraw", kFragment, &st.fs_overdraw},
                                          {kOwn, "vsWireframeMesh", kVertex, &st.vs_mesh}, {kOwn, "vsWireframeBary", kVertex, &st.vs_bary},
                                          {kOwn, "fsWireframeBary", kFragment, &st.fs_bary}, {kOwn, "fsWireframeBaryOverlay", kFragment, &st.fs_bary_overlay}};
    if (device_.capabilities().shader_barycentrics)
        asks.insert(asks.end(), {{"view_mode_edges.slang", "fsWireframeEdges", kFragment, &st.fs_edges}, {"view_mode_edges.slang", "fsWireframeOverlayEdges", kFragment, &st.fs_edges_overlay}});
    return ViewModesState::built(device_, st.build, st.ready, pipeline_maker_ == nullptr, std::move(asks));
}

bool Renderer::plain_surfaces_built() {
    if (!view_modes_) view_modes_.reset(new ViewModesState);
    ViewModesState& st = *view_modes_;
    if (st.plain_build.done()) return st.plain_ready;
    constexpr std::string_view kPlain = "view_mode_plain.slang";
    return ViewModesState::built(device_, st.plain_build, st.plain_ready, pipeline_maker_ == nullptr,
                                 {{fullscreen_vertex_file(kPlain), "vsMain", r::ShaderStage::Vertex, &st.vs_plain}, {kPlain, "fsPlain", r::ShaderStage::Fragment, &st.fs_plain}, {kPlain, "fsPlainDepth", r::ShaderStage::Fragment, &st.fs_plain_depth}});
}

// Once per material and view.
void Renderer::warn_view_refused(const Bucket& b, std::uint32_t view, bool plain) {
    const std::string key(materials_->key_of(b.material));
    if (!view_refusals_warned_.insert({key + "\n" + b.shader, view}).second) return;
    const MaterialStore::GraphShader* graph = materials_->graph_shader(b.shader);
    core::emit(core::Severity::Warning, "renderer", "material " + (key.empty() ? "#" + std::to_string(b.material) : key) + " (" + (graph != nullptr && !graph->label.empty() ? graph->label : b.shader) + ") cannot be drawn in the " + debug_view_name(view) +
                                                        " view: " + (plain ? "it is drawn in its plain form" : "its draws are left out"));
}

bool Renderer::debug_view_stands(const RenderSettings& settings, const Camera& camera) {
    if (pipeline_maker_ == nullptr || shader_debug_view(settings) == 0) return true;
    if (!plain_surfaces_built()) return view_modes_->plain_build.done();
    const std::uint32_t samples = forward_samples(settings, camera);
    const bool hdr = scene_hdr_active(settings);
    bool making = false;
    // each form the view's first frame may take
    for (const bool linear_depth : {false, true})
        for (const bool writes_depth : {false, true})
            if ((hdr || !linear_depth) && (samples == 1 || writes_depth)) (void)plain_surfaces_pipeline(samples, hdr, linear_depth, writes_depth, &making);
    return !making;
}

r::PipelineHandle Renderer::plain_surfaces_pipeline(std::uint32_t samples, bool hdr, bool linear_depth, bool writes_depth, bool* making) {
    if (!plain_surfaces_built()) return {};
    ViewModesState& st = *view_modes_;
    ViewKey key;
    key.kind = ViewKind::Plain;
    key.samples = samples;
    key.color = hdr ? r::Format::RGBA16Float : r::Format::RGBA8Srgb;
    key.lines = writes_depth;
    key.aux = linear_depth;
    key.depth = scene_depth_format();
    const bool warming = std::exchange(warming_, true);
    const r::PipelineHandle pipe = st.pipeline(*this, key, [&](std::shared_ptr<PipelineJob>& job) {
        r::GraphicsPipelineDesc pd;
        pd.vertex = st.vs_plain->object.get();
        pd.fragment = (key.aux ? st.fs_plain_depth : st.fs_plain)->object.get();
        pd.raster.cull = r::CullMode::None;
        pd.color_count = key.aux ? 2u : 1u;
        pd.color_formats[0] = key.color;
        pd.color_formats[1] = r::Format::R32Float;
        pd.samples = samples;
        pd.depth_format = key.depth;
        pd.depth.test = writes_depth;
        pd.depth.write = writes_depth;
        pd.depth.compare = r::CompareOp::Always;
        pd.name = "renderer-plain-surfaces";
        const r::PipelineHandle made = make_pipeline(pd, "view mode plain surfaces", job);
        if (job != nullptr) make_next(*job);  // it stands for all that waits before it
        return made;
    });
    warming_ = warming;
    if (making != nullptr) *making = *making || st.pending.contains(key);
    return pipe;
}

// Over the cleared targets and under the forward draws: every surface of the prepass, which a draw whose program is made covers.
void Renderer::add_plain_surfaces_pass(rg::Graph& graph, rg::TextureId color, rg::TextureId depth, rg::TextureId linear_depth, r::PipelineHandle pipe, const RenderSettings& settings) {
    rg::PassDesc p;
    p.name = "plain-surfaces";
    rg::PassAttachment a;
    a.texture = color;
    a.load = r::LoadOp::Load;
    a.store = r::StoreOp::Store;
    p.colors = {a};
    if (forward_form_ != kFormColor) { rg::PassAttachment l = a; l.texture = linear_depth; p.colors.push_back(l); }
    p.depth.texture = depth;
    p.depth.load = r::LoadOp::Load;
    p.depth.store = r::StoreOp::Store;
    const rg::TextureId normals = prepass_normals_, eye_depth = prepass_depth_;
    p.reads = {rg::ResourceUse{normals, rg::Access::ShaderRead}, rg::ResourceUse{eye_depth, rg::Access::ShaderRead}};
    PlainPush push{};
    push.view = settings.debug_view == 13u ? 2u : settings.debug_view;  // the bent normal's stand-in is the normal
    push.beyond = camera_.camera.far_plane * 0.998f;
    const float* m = raster_projection_.m;
    push.clip[0] = m[10]; push.clip[1] = m[14]; push.clip[2] = m[11]; push.clip[3] = m[15];
    const std::uint32_t w = settings.width, h = settings.height;
    p.execute = [this, pipe, push, normals, eye_depth, w, h](rg::PassContext& ctx) {
        ctx.list.set_viewport(r::Viewport{0, 0, static_cast<float>(w), static_cast<float>(h), 0, 1});
        ctx.list.set_scissor(r::Rect{0, 0, w, h});
        ctx.list.set_pipeline(pipe);
        PlainPush q = push;
        q.normals = device_.bindless_index(ctx.texture(normals));
        q.depth = device_.bindless_index(ctx.texture(eye_depth));
        ctx.list.push_constants(std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t*>(&q), sizeof q));
        ctx.list.draw(3, 1, 0, 0);
    };
    (void)graph.add_pass(std::move(p));
}

// source: own, manual 15 "View work"
void Renderer::add_overdraw_counts(rg::Graph& graph, rg::BufferId indirect, const RenderSettings& settings, std::uint32_t impostor) {
    const std::uint32_t w = settings.width, h = settings.height;
    work_->pixels = static_cast<std::uint64_t>(w) * h;
    if (!device_.capabilities().independent_blend) return;
    if (!view_modes_) view_modes_.reset(new ViewModesState);
    auto& st = *view_modes_;
    if (!ViewModesState::built(device_, st.count_build, st.count_ready, pipeline_maker_ == nullptr,
        {{"view_work.slang", "fsFragmentCount", r::ShaderStage::Fragment, &st.fs_count}})) return;

    struct Draw {
        std::size_t bucket;
        std::uint32_t variant;
        MaterialPass pass;
        r::PipelineHandle pipe;
    };
    std::array<std::vector<Draw>, 3> draws;
    bool complete = true;
    const bool warm = std::exchange(warming_, true);
    for (std::size_t i = 0; i < buckets_.size(); ++i) {
        const Bucket& b = buckets_[i];
        if (b.transparent || b.undrawn || b.store_first == kRunNone) continue;
        const auto* rec = materials_->record(b.material);
        const bool clip = b.program == kImpostorProgram || b.program == kTerrainHolesProgram ||
                          (rec && (rec->flags & (kAlphaClip | kTerrainHoles)) != 0);
        const std::size_t source = b.vegetation != kRunNone ? 0u : b.terrain_range != kRunNone ? 1u : 2u;
        for (int step = 0; step < (clip ? 2 : 1); ++step) {
            const bool survivor = step != 0;
            const auto pass = survivor ? MaterialPass::DepthNormals : MaterialPass::Occlusion;
            const StagesOf drawn = survivor ? depth_normals_stages(b, false, false) : StagesOf{b.variant & ~static_cast<std::uint32_t>(kLitDebug), kPassStages};
            const std::uint32_t variant = drawn.variant;
            const auto* stages = material_stages(b.program, variant, drawn.group);
            if (!stages || (survivor && b.skin_split)) { complete = false; continue; }
            const auto* fragment = survivor ? stage_of(*stages, pass) : st.fs_count.get();
            if (!fragment) { complete = false; continue; }
            const ViewKind kind = survivor ? ViewKind::Survivor : clip ? ViewKind::Tested : ViewKind::Count;
            const ViewKey key{kind, b.program, variant, unpack_render_state(b.render_state).cull, b.layout, 1u, r::Format::RGBA16Float, b.flipped, false, false};
            const auto pipe = st.pipeline(*this, key, [&](std::shared_ptr<PipelineJob>& job) {
                ViewKey additive = key;
                additive.kind = ViewKind::Overdraw;
                auto pd = view_desc(additive, camera_depth(device_));
                pd.depth_format = r::Format::D32Float;
                pd.color_count = 2;
                pd.color_formats[1] = r::Format::R32Float;
                pd.blend[1].write_mask = 0;
                pd.blend[0].write_mask = survivor ? 8 : clip ? 3 : 1;
                pd.name = "opaque-fragment-count";
                return make_material_vertex_pipeline(b.program, variant, key.cull, b.layout, fragment, pd, "opaque fragment count", job);
            });
            if (!pipe.valid()) { complete = false; continue; }
            draws[source].push_back({i, variant, pass, pipe});
        }
    }
    warming_ = warm;
    if (!complete) return;

    CameraBlock cb;
    std::memcpy(&cb, camera_block_.data(), sizeof cb);
    cb.reflections[1] = 0;  // the depth-normals survivor writes one into alpha
    const auto constants = frame_buffer({reinterpret_cast<const std::uint8_t*>(&cb), sizeof cb}, r::BufferUsage::Constant, "count-camera");
    const auto materials = materials_->buffer();
    const auto pitch = r::texture_copy_pitch(w * 8);
    const std::uint64_t bytes = static_cast<std::uint64_t>(pitch) * h;
    if (bytes > st.count_bytes) {
        if (st.count_buffer.valid()) device_.destroy(st.count_buffer);
        r::BufferDesc rb;
        rb.size = bytes * draws.size();
        rb.memory = r::MemoryKind::Readback;
        rb.usage = r::BufferUsage::CopyDest;
        rb.name = "fragment-count-readback";
        st.count_buffer = device_.create_buffer(rb);
        st.count_bytes = st.count_buffer.valid() ? bytes : 0;
        if (!st.count_buffer.valid()) return;
    }
    st.count_pitch = pitch;
    st.count_width = w;
    st.count_height = h;
    st.count_mask = 0;
    for (std::size_t j = 0; j < draws.size(); ++j) {
        if (draws[j].empty()) continue;
        st.count_mask |= 1u << j;
        r::TextureDesc td;
        td.width = w;
        td.height = h;
        td.format = r::Format::RGBA16Float;
        td.usage = r::TextureUsage::RenderTarget | r::TextureUsage::CopySource;
        td.name = "opaque-count";
        const auto id = graph.create_texture(td);
        rg::PassDesc p;
        p.name = j == 0 ? "count-plants" : j == 1 ? "count-terrain" : "count-other";
        rg::PassAttachment a;
        a.texture = id;
        a.load = r::LoadOp::Clear;
        a.store = r::StoreOp::Store;
        a.clear[0] = a.clear[1] = a.clear[2] = a.clear[3] = 0;
        p.colors.push_back(a);
        td.format = r::Format::R32Float;
        td.usage = r::TextureUsage::RenderTarget;
        td.name = "count-linear-depth";
        a.texture = graph.create_texture(td);
        p.colors.push_back(a);
        td.format = r::Format::D32Float;
        td.usage = r::TextureUsage::DepthStencil;
        td.name = "count-depth";
        p.depth.texture = graph.create_texture(td);
        p.depth.clear_depth = camera_depth(device_).clear();
        p.depth.load = r::LoadOp::Clear;
        p.reads = {rg::ResourceUse{indirect, rg::Access::IndirectArgument}};
        for (const auto& u : procedural_reads_) p.reads.push_back(u);
        p.execute = [this, batch = std::move(draws[j]), w, h, settings, constants, materials, impostor](rg::PassContext& ctx) {
            ctx.list.set_viewport(r::Viewport{0, 0, static_cast<float>(w), static_cast<float>(h), 0, 1});
            ctx.list.set_scissor(r::Rect{0, 0, w, h});
            BindlessWindowTracker windows(ctx.list, &window_switches_);
            for (const auto& d : batch) {
                const auto& b = buckets_[d.bucket];
                windows.use(b.window);
                ctx.list.set_pipeline(d.pipe);
                bind_material_program(ctx.list, b.program, d.variant, d.pass, materials, kPassStages, b.store_offset, false, constants);
                bind_material_record(ctx.list, b.program, d.variant, d.pass, b.material);
                const auto& lod = meshes_->mesh(b.mesh)->lods[b.lod];
                bind_mesh_streams(ctx.list, b, lod);
                if (b.draw_buffer.valid()) bind_draw_buffer(ctx.list, b, d.pass);
                const auto material = program_is_water(b.program) ? b.record : MaterialStore::gpu_index(b.material);
                const GpuDrawPush push{camera_draw_base(b, d.bucket), kRunNone, 0u, b.program == kImpostorProgram ? impostor : 0u,
                    material, kRunNone, kRunNone, 0u, b.draw_base, b.draw_stride, graph_instance_base_, 1u};
                ctx.list.push_constants(push_bytes(push));
                if (b.vegetation != kRunNone) draw_vegetation(ctx.list, b, push, false);
                else draw_camera_bucket(ctx.list, b, d.bucket, lod, settings);
            }
        };
        (void)graph.add_pass(std::move(p));
        rg::PassDesc copy;
        copy.name = "opaque-count-readback";
        copy.queue = r::QueueType::Copy;
        copy.reads = {rg::ResourceUse{id, rg::Access::CopySource}};
        copy.side_effects = true;
        copy.execute = [id, w, h, pitch, offset = j * bytes, buffer = st.count_buffer](rg::PassContext& ctx) {
            r::TextureRegion region;
            region.width = w;
            region.height = h;
            ctx.list.copy_texture_to_buffer(ctx.texture(id), region, buffer, offset, pitch);
        };
        (void)graph.add_pass(std::move(copy));
    }
    work_->coverage_ready = true;
}

void Renderer::read_overdraw_counts(ViewWork& work) {
    const auto& st = *view_modes_;
    if (!st.count_mask) return;
    device_.wait_idle();
    const auto* data = static_cast<const std::uint16_t*>(device_.map(st.count_buffer));
    if (!data) { work.coverage_ready = false; return; }
    // Binary16 holds every integer through 2048. A saturated channel cannot prove its count.
    const auto count = [&](std::uint16_t bits) -> std::uint32_t {
        if (!bits) return 0;
        if (bits < 0x3C00u || bits >= 0x6800u) { work.coverage_ready = false; return 0; }
        return (1024u | (bits & 1023u)) >> (25u - (bits >> 10));
    };
    for (std::size_t j = 0; j < work.coverage.size(); ++j) if ((st.count_mask & (1u << j)) != 0) {
        auto& c = work.coverage[j];
        for (std::uint32_t y = 0; y < st.count_height; ++y) {
            const auto* line = data + (j * st.count_height + y) * (st.count_pitch / 2);
            for (std::uint32_t x = 0; x < st.count_width; ++x) {
                c.fragments += count(line[4 * x]);
                c.tested += count(line[4 * x + 1]);
                c.survived += count(line[4 * x + 3]);
            }
        }
        if (c.survived > c.tested) work.coverage_ready = false;
    }
    device_.unmap(st.count_buffer);
}

void Renderer::add_view_mode_pass(rg::Graph& graph, rg::TextureId color, rg::TextureId depth, rg::BufferId indirect_id, std::uint32_t samples, const RenderSettings& settings) {
    const bool built = view_modes_built();
    ViewModesState& st = *view_modes_;
    if (st.build.done() && !st.ready) return;

    const bool overdraw = settings.debug_view == kOverdrawDebugView;
    const bool shaded_wire = settings.debug_view == kShadedWireframeDebugView;
    const bool use_bary = !overdraw && (!device_.capabilities().wireframe_fill || settings.wireframe_barycentric);
    const bool edges = !overdraw && !use_bary && device_.capabilities().shader_barycentrics, line_fill = !use_bary && !edges;
    const ViewKind kind = overdraw ? ViewKind::Overdraw : shaded_wire ? ViewKind::ShadedWire : ViewKind::Wire;
    const r::Format color_format = frame_scene_hdr_ ? r::Format::RGBA16Float : r::Format::RGBA8Srgb;
    const r::Format depth_format = scene_depth_format();

    // Invalidate cached barycentric geometry when meshes change.
    if (st.mesh_serial != meshes_->serial()) {
        for (auto& [k, m] : st.bary_meshes) if (m.vb.valid()) device_.destroy(m.vb);
        st.bary_meshes.clear();
        st.mesh_serial = meshes_->serial();
    }

    const Shader* const fragment = !built ? nullptr : overdraw ? st.fs_overdraw.get() : edges ? (shaded_wire ? st.fs_edges_overlay : st.fs_edges).get() : (shaded_wire ? st.fs_wireframe_overlay : st.fs_wireframe).get();
    enum class Drawn : std::uint8_t { Ready, Waits, Refused };
    std::set<ViewKey> waiting;
    std::uint32_t meshes_coming = 0;  // levels whose triangles the GPU still copies
    const bool warming = std::exchange(warming_, true);
    // the bucket through the vertex stage of a program with the mode's fragment
    const auto own_pipeline = [&](const Bucket& b, std::uint32_t program, std::uint32_t variant, bool lines, bool plain, r::PipelineHandle& pipe) {
        const ViewKey key{kind, program, variant, overdraw ? 0u : unpack_render_state(b.render_state).cull, b.layout, samples, color_format, b.flipped, lines, false, depth_format};
        if (!built || (material_stages(program, variant) == nullptr && stages_in_making(program, variant))) { waiting.insert(key); return Drawn::Waits; }
        pipe = st.pipeline(*this, key, [&](std::shared_ptr<PipelineJob>& job) {
            const std::string cause = "view mode " + std::string(kind_name(kind)) + (plain ? " in the plain form of material " : " of material ") + b.shader + " program " + std::to_string(program) + " variant " + std::to_string(variant) + " layout " + std::to_string(b.layout);
            const r::ObjectCause asked(cause);
            return make_material_vertex_pipeline(program, variant, key.cull, b.layout, fragment, view_desc(key, camera_depth(device_)), cause, job);
        });
        if (pipe.valid()) return Drawn::Ready;
        if (!st.pending.contains(key)) return Drawn::Refused;
        waiting.insert(key);
        return Drawn::Waits;
    };
    // the bucket's own triangles, unrolled, through the mode's own vertex stage
    const auto bary_pipeline = [&](const Bucket& b, r::PipelineHandle& pipe) {
        const ViewKey key{kind, kNoProgram, kUnrolled, overdraw ? 0u : unpack_render_state(b.render_state).cull, 0u, samples, color_format, b.flipped, false, false, depth_format};
        if (!built) { waiting.insert(key); return Drawn::Waits; }
        pipe = st.pipeline(*this, key, [&](std::shared_ptr<PipelineJob>& job) {
            static constexpr r::VertexBufferLayout kBaryBuffers[] = {{sizeof(BaryVertex), false, false}};
            static constexpr r::VertexAttribute kBaryAttrs[] = {{0, r::VertexFormat::Float3, 0, 0, "POSITION", 0}, {1, r::VertexFormat::Float3, 12, 0, "TEXCOORD", 0}};
            r::GraphicsPipelineDesc pd = view_desc(key, camera_depth(device_));
            pd.vertex = st.vs_bary->object.get();
            pd.fragment = (overdraw ? st.fs_overdraw : shaded_wire ? st.fs_bary_overlay : st.fs_bary)->object.get();
            pd.vertex_buffers = kBaryBuffers;
            pd.attributes = kBaryAttrs;
            return make_pipeline(pd, "view mode " + std::string(kind_name(kind)) + " of unrolled triangles", job);
        });
        if (pipe.valid()) return Drawn::Ready;
        if (!st.pending.contains(key)) return Drawn::Refused;
        waiting.insert(key);
        return Drawn::Waits;
    };

    // the bucket's own mesh through the mode's own vertex stage
    const auto mesh_pipeline = [&](const Bucket& b, r::PipelineHandle& pipe) {
        const ViewKey key{kind, kNoProgram, kOwnMesh, overdraw ? 0u : unpack_render_state(b.render_state).cull, b.layout, samples, color_format, b.flipped, line_fill, false, depth_format};
        if (!built) { waiting.insert(key); return Drawn::Waits; }
        pipe = st.pipeline(*this, key, [&](std::shared_ptr<PipelineJob>& job) {
            static constexpr r::VertexAttribute kMeshAttrs[] = {{0, r::VertexFormat::Float3, 0, 0, "POSITION", 0}, {1, r::VertexFormat::Float2, 48, 0, "TEXCOORD", 1}};
            const VertexInput input = vertex_input(kMeshAttrs, 0, b.layout);
            r::GraphicsPipelineDesc pd = view_desc(key, camera_depth(device_));
            pd.vertex = st.vs_mesh->object.get();
            pd.fragment = fragment->object.get();
            pd.vertex_buffers = input.buffers;
            pd.attributes = input.attributes;
            return make_pipeline(pd, "view mode " + std::string(kind_name(kind)) + " of a mesh alone", job);
        });
        if (pipe.valid()) return Drawn::Ready;
        if (!st.pending.contains(key)) return Drawn::Refused;
        waiting.insert(key);
        return Drawn::Waits;
    };

    auto ensure_monotonic_ib = [&](std::uint32_t count) {
        if (count <= st.monotonic_count && st.monotonic_ib.valid()) return;
        if (st.monotonic_ib.valid()) device_.destroy(st.monotonic_ib);
        std::vector<std::uint32_t> idx(count);
        for (std::uint32_t i = 0; i < count; ++i) idx[i] = i;
        r::BufferDesc bd;
        bd.size = static_cast<std::uint64_t>(count) * sizeof(std::uint32_t);
        bd.usage = r::BufferUsage::Index;
        bd.name = "view-modes-monotonic-ib";
        st.monotonic_ib = r::create_drawn_buffer(device_, bd, std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t*>(idx.data()), idx.size() * sizeof(std::uint32_t)));
        st.monotonic_count = count;
    };

    // nullopt: the level's triangles are on their way
    auto get_bary_mesh = [&](const Bucket& b) -> std::optional<ViewModesState::BaryMesh> {
        const BaryMeshKey key{b.mesh, b.lod, b.base_vertex};
        if (const auto it = st.bary_meshes.find(key); it != st.bary_meshes.end()) return it->second;
        ViewModesState::BaryMesh out;
        std::vector<float> pos;
        std::vector<std::uint32_t> idx;
        const MeshStore::LodRead read = meshes_->read_lod_triangles(b.mesh, b.lod, pos, idx, pipeline_maker_ == nullptr);
        if (read == MeshStore::LodRead::Pending) return std::nullopt;
        if (read == MeshStore::LodRead::Ready) {
            const std::size_t vcount = pos.size() / 3;
            const std::size_t tris = idx.size() / 3;
            std::vector<BaryVertex> verts;
            verts.reserve(tris * 3);
            static constexpr float kBary[3][3] = {{1, 0, 0}, {0, 1, 0}, {0, 0, 1}};
            for (std::size_t t = 0; t < tris; ++t) {
                for (int c = 0; c < 3; ++c) {
                    const std::uint32_t vi = idx[t * 3 + static_cast<std::size_t>(c)] + b.base_vertex;
                    const float* p = vi < vcount ? pos.data() + static_cast<std::size_t>(vi) * 3 : nullptr;
                    verts.push_back(BaryVertex{p ? p[0] : 0.0f, p ? p[1] : 0.0f, p ? p[2] : 0.0f, kBary[c][0], kBary[c][1], kBary[c][2]});
                }
            }
            if (!verts.empty()) {
                r::BufferDesc bd;
                bd.size = static_cast<std::uint64_t>(verts.size()) * sizeof(BaryVertex);
                bd.usage = r::BufferUsage::Vertex;
                bd.name = "view-modes-bary-vb";
                out.vb = r::create_drawn_buffer(device_, bd, std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t*>(verts.data()), verts.size() * sizeof(BaryVertex)));
                out.vertex_count = static_cast<std::uint32_t>(verts.size());
                ensure_monotonic_ib(out.vertex_count);
            }
        }
        st.bary_meshes[key] = out;
        return out;
    };

    // Every pipeline and barycentric buffer before the recording.
    struct DrawItem {
        std::size_t bucket = 0;
        r::PipelineHandle pipe;
        std::uint32_t program = kNoProgram, variant = 0;  // whose vertex stage draws it; kNoProgram: the mode's own over kUnrolled or kOwnMesh
        r::BufferHandle bary_vb;
        std::uint32_t bary_count = 0;
    };
    auto draws = std::make_shared<std::vector<DrawItem>>();
    draws->reserve(buckets_.size());
    const auto mesh_is_its_shape = [](const Bucket& b) { return !b.draw_buffer.valid() && b.vegetation == 0xFFFFFFFFu; };
    // false: the mesh alone is not the bucket's shape, or cannot be read
    const auto unroll = [&](std::size_t i, const Bucket& b) {
        if (!mesh_is_its_shape(b)) return false;
        const std::optional<ViewModesState::BaryMesh> made = get_bary_mesh(b);
        if (!made) { ++meshes_coming; return true; }
        const ViewModesState::BaryMesh& bm = *made;
        if (!bm.vb.valid() || bm.vertex_count < 3) return false;
        r::PipelineHandle pipe;
        const Drawn drawn = bary_pipeline(b, pipe);
        if (drawn == Drawn::Ready) draws->push_back(DrawItem{i, pipe, kNoProgram, kUnrolled, bm.vb, bm.vertex_count});
        return drawn != Drawn::Refused;
    };
    // a refused material's bucket: its mesh as the device holds it, a skinned body's in its pose
    const auto draw_own_mesh = [&](std::size_t i, const Bucket& b) {
        if (!mesh_is_its_shape(b)) return false;
        r::PipelineHandle pipe;
        const Drawn drawn = mesh_pipeline(b, pipe);
        if (drawn == Drawn::Ready) draws->push_back(DrawItem{i, pipe, kNoProgram, kOwnMesh, {}, 0});
        return drawn != Drawn::Refused;
    };
    // the engine's own ground stands in for a surface graph's
    const auto ground_program = [&](std::uint32_t program) {
        if (program < kMaterialPrograms || program >= programs_.size() || programs_[program] == nullptr) return kNoProgram;
        const shadergraph::ShaderDomain domain = programs_[program]->domain;
        return domain == shadergraph::ShaderDomain::Terrain ? kTerrainProgram : domain == shadergraph::ShaderDomain::TerrainHoles ? kTerrainHolesProgram : kNoProgram;
    };
    for (std::size_t i = 0; i < buckets_.size(); ++i) {
        const Bucket& b = buckets_[i];
        if (overdraw && settings.procedural_overdraw && b.sort_class != 1) continue;
        if (b.sprite_stencil == 1 || b.sprite_stencil == 2) continue;
        // Only the sheet is a shape. The procedural measurement also counts the foam, spray and wet rock.
        if (b.program == kWaterFallProgram && (b.variant & 0xFu) >= 2u && !(overdraw && settings.procedural_overdraw)) continue;
        if (use_bary && unroll(i, b)) continue;
        // without line fill a shape its shader makes is shown filled; the shaded view has its surface already
        if (use_bary && shaded_wire) continue;
        r::PipelineHandle pipe;
        Drawn drawn = own_pipeline(b, b.program, b.variant, line_fill, false, pipe);
        std::uint32_t program = b.program, variant = b.variant;
        if (drawn == Drawn::Refused) {
            program = ground_program(b.program);
            variant = 0;
            const bool plain = program != kNoProgram ? (drawn = own_pipeline(b, program, variant, line_fill, true, pipe)) != Drawn::Refused : draw_own_mesh(i, b);
            warn_view_refused(b, settings.debug_view, plain);
        }
        if (drawn == Drawn::Ready) draws->push_back(DrawItem{i, pipe, program, variant, {}, 0});
    }
    warming_ = warming;
    stats_.view_waiting += static_cast<std::uint32_t>(waiting.size()) + meshes_coming;
    if (draws->empty() && (!waiting.empty() || meshes_coming != 0)) return;  // the lit frame stands until the first of them is made

    rg::PassDesc p;
    p.name = overdraw ? "view-mode-overdraw" : shaded_wire ? "view-mode-shaded-wireframe" : "view-mode-wireframe";
    rg::PassAttachment a;
    a.texture = color;
    a.load = shaded_wire ? r::LoadOp::Load : r::LoadOp::Clear;
    a.store = r::StoreOp::Store;
    if (overdraw) { a.clear[0] = 0.0f; a.clear[1] = 0.0f; a.clear[2] = 0.0f; a.clear[3] = 1.0f; }
    else { a.clear[0] = 0.025f; a.clear[1] = 0.028f; a.clear[2] = 0.036f; a.clear[3] = 1.0f; }
    p.colors = {a};
    if (!overdraw) {
        p.depth.texture = depth;
        p.depth.load = r::LoadOp::Load;
        p.depth.store = r::StoreOp::DontCare;
    }
    p.reads = {rg::ResourceUse{indirect_id, rg::Access::IndirectArgument}};
    for (const rg::ResourceUse& u : procedural_reads_) p.reads.push_back(u);  // what the ground's and the plants' passes wrote
    p.side_effects = true;

    const r::BufferHandle materials = materials_->buffer();
    const r::BufferHandle mono_ib = st.monotonic_ib;
    const std::uint32_t w = settings.width, h = settings.height;
    const float sea_level = water_frame_.level - render_origin_.y;
    p.execute = [this, draws, materials, mono_ib, settings, samples, w, h, sea_level](rg::PassContext& ctx) {
        const ViewModesState& vs = *view_modes_;
        ctx.list.set_viewport(r::Viewport{0, 0, static_cast<float>(w), static_cast<float>(h), 0, 1});
        ctx.list.set_scissor(r::Rect{0, 0, w, h});
        r::PipelineHandle bound;
        std::uint64_t bound_store = 0;
        std::uint32_t bound_material = 0xFFFFFFFFu;
        BindlessWindowTracker windows(ctx.list, &window_switches_);
        std::optional<Bucket> stand_in;  // a bucket drawn through another program
        for (const DrawItem& d : *draws) {
            if (d.program != kNoProgram && d.program != buckets_[d.bucket].program) { stand_in = buckets_[d.bucket]; stand_in->program = d.program; stand_in->variant = d.variant; }
            else stand_in.reset();
            const Bucket& b = stand_in ? *stand_in : buckets_[d.bucket];
            if (b.store_first == kRunNone) continue;
            const GpuLod& lod = meshes_->mesh(b.mesh)->lods[b.lod];
            windows.use(b.window);
            if (d.program == kNoProgram) {
                const bool own_mesh = d.variant == kOwnMesh;
                if (d.pipe != bound || b.store_offset != bound_store) {
                    bound_store = b.store_offset;
                    ctx.list.set_pipeline(d.pipe);
                    for (const r::ShaderBinding& sb : (own_mesh ? vs.vs_mesh : vs.vs_bary)->bindings) {
                        if (sb.name == "gCamera") ctx.list.set_parameter_buffer(r::BindingKind::ConstantBuffer, sb.slot, camera_buffer_, 0);
                        else if (sb.name == "gInstances") ctx.list.set_parameter_buffer(r::BindingKind::StorageBuffer, sb.slot, instance_buffer_, b.store_offset);
                    }
                    bound = d.pipe;
                }
                if (own_mesh) {
                    ctx.list.set_vertex_buffer(0, lod.vertices, lod.vertex_offset);
                    if (b.layout != 0) ctx.list.set_vertex_buffer(1, default_vertex_, 0);
                    ctx.list.set_index_buffer(lod.indices, lod.index_type, lod.index_offset);
                } else {
                    ctx.list.set_vertex_buffer(0, d.bary_vb, 0);
                    ctx.list.set_index_buffer(mono_ib, r::IndexType::UInt32, 0);
                }
                const ViewModePush push{camera_draw_base(b, d.bucket), program_is_water(b.program) ? 1u : 0u, sea_level, 0u};
                ctx.list.push_constants(std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t*>(&push), sizeof push));
                if (own_mesh) {
                    draw_camera_bucket(ctx.list, b, d.bucket, lod, settings);
                } else if (b.base_vertex != 0) {
                    ctx.list.draw_indexed(b.index_count != 0 ? b.index_count : d.bary_count, b.instance_count, b.first_index, 0, 0);
                } else {
                    GpuLod bary_lod = lod;
                    bary_lod.vertices = d.bary_vb;
                    bary_lod.vertex_offset = 0;
                    bary_lod.indices = mono_ib;
                    bary_lod.index_type = r::IndexType::UInt32;
                    bary_lod.index_offset = 0;
                    bary_lod.vertex_count = d.bary_count;
                    bary_lod.index_count = d.bary_count;
                    draw_camera_bucket(ctx.list, b, d.bucket, bary_lod, settings);
                }
            } else {
                if (d.pipe != bound || b.store_offset != bound_store) {
                    bound_store = b.store_offset;
                    ctx.list.set_pipeline(d.pipe);
                    bind_material_program(ctx.list, b.program, b.variant, MaterialPass::Occlusion, materials, kPassStages, b.store_offset);
                    bound = d.pipe;
                    bound_material = 0xFFFFFFFFu;
                }
                if (b.material != bound_material) {
                    bind_material_record(ctx.list, b.program, b.variant, MaterialPass::Occlusion, b.material);
                    bound_material = b.material;
                }
                bind_mesh_streams(ctx.list, b, lod);
                if (b.draw_buffer.valid()) bind_draw_buffer(ctx.list, b, MaterialPass::Occlusion);
                const bool water = program_is_water(b.program);
                const GpuDrawPush push{camera_draw_base(b, d.bucket), 0xFFFFFFFFu, 0u, 0u, water ? b.record : MaterialStore::gpu_index(b.material), 0xFFFFFFFFu, 0xFFFFFFFFu, 0u, b.draw_base, b.draw_stride, graph_instance_base_, samples};
                ctx.list.push_constants(push_bytes(push));
                if (b.vegetation != 0xFFFFFFFFu) draw_vegetation(ctx.list, b, push);
                else draw_camera_bucket(ctx.list, b, d.bucket, lod, settings);
            }
        }
    };
    (void)graph.add_pass(std::move(p));
}

}  // namespace jage::renderer
