#include "jage/core/command_part.hpp"
// source: own, manual 15 "Drawing with materials"

// Material draws into textures: Graphics.Blit with a material, a mesh drawn with a material into a texture, the CLI command and the probe.
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

#include "jage/assets/image.hpp"
#include "jage/core/command.hpp"
#include "jage/core/diagnostics.hpp"
#include "jage/core/profiler.hpp"
#include "jage/core/saturate.hpp"
#include "jage/jobs/jobs.hpp"
#include "jage/platform/file.hpp"
#include "jage/renderer/graph_materials.hpp"
#include "jage/renderer/renderer.hpp"
#include "jage/renderer/project_assets.hpp"
#include "jage/shadergraph/material.hpp"
#include "jage/shadergraph/tools.hpp"
#include "material_slots.hpp"
#include "shader_internal.hpp"

namespace jage::renderer {
namespace r = rhi;
namespace rg = rendergraph;

namespace {

bool refuse(const std::string& msg) {
    core::emit(core::Severity::Error, "renderer", "material draw: " + msg);
    return false;
}

bool finite_matrix(const Mat4& m) noexcept {
    for (const float v : m.m) if (!std::isfinite(v)) return false;
    return true;
}

// The names a blit binds its source under, so a shader that asks for any of them reads it.
constexpr std::string_view kMainTextures[] = {"_BlitTexture", "_MainTex", "_BaseMap"};

// The texture slots of a library record, for the self-hazard check.
bool record_reads(const GpuMaterial& m, std::uint32_t index, const WindowRegistry& windows) {
    if (index == 0) return false;
    for (const MaterialTextureSlot& s : kMaterialTextureSlots) if (s.map != nullptr && windows.source(m.*(s.map)) == index) return true;
    return false;
}

}  // namespace

bool Renderer::blit(std::uint64_t source, std::uint64_t dest, std::uint64_t material, std::int32_t pass) {
    apply_staged_texture_draws();
    if (pass != 0 && pass != -1) return refuse("pass " + std::to_string(pass) + ": a JAGE material draws one colour pass, 0 (or -1 for every pass)");
    if (!ready_) return refuse("the renderer is not ready");
    if (material_draw_triangle_ == 0) {
        // one triangle over the target: clip xy -1 to 3, uv 0 to 2 with v 0 at the top row
        assets::MeshPrimitive tri;
        tri.name = "material-draw-triangle";
        tri.positions = {{-1, -1, 0}, {3, -1, 0}, {-1, 3, 0}};
        tri.normals = {{0, 0, 1}, {0, 0, 1}, {0, 0, 1}};
        tri.tangents = {{1, 0, 0, 1}, {1, 0, 0, 1}, {1, 0, 0, 1}};
        tri.uv0 = {{0, 1}, {2, 1}, {0, -1}};
        tri.uv1 = tri.uv0;
        tri.colors = {{1, 1, 1, 1}, {1, 1, 1, 1}, {1, 1, 1, 1}};
        tri.indices = {0, 1, 2};
        tri.bounds_min = {-1, -1, 0};
        tri.bounds_max = {3, 3, 0};
        material_draw_triangle_ = meshes_->add_primitive("jage/material-draw/triangle", tri);
        if (material_draw_triangle_ == 0) return refuse("the full-screen triangle did not upload");
    }
    return draw_material_into(dest, source, material, material_draw_triangle_, Mat4{}, Mat4{}, false, schema::Color{}, true);
}

bool Renderer::draw_mesh_into(std::uint64_t dest, const MeshIntoParams& params) {
    apply_staged_texture_draws();
    if (!ready_) return refuse("the renderer is not ready");
    if (!finite_matrix(params.world) || !finite_matrix(params.view_projection)) return refuse("a matrix holds a value that is not finite");
    if (!std::isfinite(params.clear_color.r) || !std::isfinite(params.clear_color.g) || !std::isfinite(params.clear_color.b) || !std::isfinite(params.clear_color.a))
        return refuse("the clear colour holds a value that is not finite");
    sync_runtime_assets();
    const std::uint32_t mesh = bound_mesh(submesh_id(params.mesh, params.submesh));
    if (mesh == 0 || meshes_->mesh(mesh) == nullptr || meshes_->mesh(mesh)->lods.empty())
        return refuse("mesh " + std::to_string(params.mesh) + " submesh " + std::to_string(params.submesh) + " has nothing uploaded");
    return draw_material_into(dest, 0, params.material, mesh, params.world, params.view_projection, params.clear, params.clear_color, false);
}

bool Renderer::draw_material_into(std::uint64_t dest, std::uint64_t source, std::uint64_t material, std::uint32_t mesh_index, const Mat4& world, const Mat4& view_projection, bool clear, const schema::Color& clear_color, bool full_screen) {
    JAGE_PROFILE_ZONE("material-draw", "renderer");
    if (dest == 0) return refuse("the destination id is zero");
    if (source != 0 && source == dest) return refuse("the source texture is the destination; draw into a second texture and swap (ping-pong)");
    RenderTextureSlot* dst_rt = nullptr;
    RuntimeTextureSlot* dst_runtime = nullptr;
    std::uint32_t dst_w = 0, dst_h = 0;
    if (const auto it = render_textures_.find(dest); it != render_textures_.end()) {
        dst_rt = &it->second;
        dst_w = dst_rt->width; dst_h = dst_rt->height;
    } else if (const auto tit = runtime_textures_.find(dest); tit != runtime_textures_.end()) {
        dst_runtime = &tit->second;
        dst_w = dst_runtime->texture.width(); dst_h = dst_runtime->texture.height();
    } else {
        return refuse("unknown destination texture " + std::to_string(dest));
    }
    if (dst_w == 0 || dst_h == 0) return refuse("the destination has zero extent");
    if (material == 0) return refuse("no material");
    sync_runtime_assets();
    const std::uint32_t base = bound_material(material);
    if (base == 0xFFFFFFFFu || materials_->record(base) == nullptr) return refuse("material " + std::to_string(material) + " is not bound to the renderer");

    // the source: a render texture, a runtime texture (drawn on the GPU or uploaded) or a texture of the store
    r::TextureHandle src_handle;
    r::ResourceState src_state = r::ResourceState::ShaderRead;
    RenderTextureSlot* src_rt = nullptr;
    RuntimeTextureSlot* src_drawn = nullptr;
    const std::string src_key = source != 0 ? texture_reference(source) : std::string();
    if (source != 0) {
        if (const auto it = render_textures_.find(source); it != render_textures_.end()) {
            src_rt = &it->second;
            if (!src_rt->texture.valid() && !bind_render_texture(source, src_rt->width, src_rt->height)) return refuse("the released source render texture did not bind");
            src_handle = src_rt->texture;
            src_state = src_rt->state;
        } else if (const auto tit = runtime_textures_.find(source); tit != runtime_textures_.end()) {
            RuntimeTextureSlot& s = tit->second;
            const bool cpu_dirty = s.uploaded_pixels_version != s.texture.pixels_version() || s.gpu_width != s.texture.width() || s.gpu_height != s.texture.height();
            if (s.drawable && s.gpu_texture.valid() && !cpu_dirty) {
                src_drawn = &s;
                src_handle = s.gpu_texture;
                src_state = s.state;
            } else {
                if ((textures_->find(src_key) == 0 || cpu_dirty) && !apply_texture(source)) return refuse("the source runtime texture did not upload");
                submit_uploads();
                src_handle = textures_->texture(src_key);
            }
        } else {
            submit_uploads();
            src_handle = textures_->texture(src_key);
        }
        if (!src_handle.valid()) return refuse("unknown source texture " + std::to_string(source));
    }

    // the destination: a released render texture binds again, a runtime texture is promoted on its first draw
    r::TextureHandle dst_handle;
    r::ResourceState dst_state = r::ResourceState::Common;
    if (dst_rt != nullptr) {
        if (!dst_rt->texture.valid() && !bind_render_texture(dest, dst_rt->width, dst_rt->height)) return refuse("the released destination render texture did not bind");
        dst_handle = dst_rt->texture;
        dst_state = dst_rt->state;
    } else {
        if (!promote_runtime_texture(dest, *dst_runtime)) return false;
        dst_handle = dst_runtime->gpu_texture;
        dst_state = dst_runtime->state;
    }
    if (src_handle.valid() && src_handle == dst_handle) return refuse("the source texture is the destination's texture");

    // the source as the material's main texture: the graph's _BlitTexture, _MainTex or _BaseMap, the library's _BaseMap
    std::uint32_t index = base;
    if (source != 0) {
        if (material_draw_block_ == 0) material_draw_block_ = create_property_block();
        PropertyBlock* block = property_block(material_draw_block_);
        if (block == nullptr) return refuse("the source binding did not allocate");
        block->clear();
        if (const GraphMaterialLayout* layout = materials_->graph_layout(base)) {
            for (const std::string_view name : kMainTextures)
                for (const GraphMaterialLayout::Slot& s : layout->textures) if (s.reference == name) block->set_texture(name, src_key);
        } else {
            block->set_texture("_BaseMap", src_key);
        }
        if (!block->empty()) index = resolve_material(base, material_draw_block_);
    }
    const GpuMaterial* rec = materials_->record(index);
    if (rec == nullptr) return refuse("material " + std::to_string(material) + " has no record");
    const std::uint32_t dst_index = textures_->find(texture_reference(dest));
    // a record on texture slots names a window alias of the texture (manual 15, "Texture windows")
    const WindowRegistry& windows = *materials_->window_registry();
    bool reads_dest = record_reads(*rec, dst_index, windows);
    if (materials_->graph_layout(base) != nullptr) {
        const std::span<const std::uint32_t> words = materials_->graph_block_words(index);
        for (const std::uint32_t w : materials_->graph_texture_words(index)) if (w < words.size() && dst_index != 0 && windows.source(words[w]) == dst_index) reads_dest = true;
    }
    // a shader global the material's program reads may hold the destination as well
    if (reads_global_texture(base, dst_handle) || reads_global_texture(index, dst_handle)) reads_dest = true;
    if (reads_dest) return refuse("material " + std::to_string(material) + " samples the destination texture");

    RenderSettings settings;
    settings.width = dst_w;
    settings.height = dst_h;
    settings.msaa = 1;
    Bucket b = instance_bucket(index, mesh_index, 0, false, false, false, settings, 0, low_profile_, false);
    const GpuMesh* gm = meshes_->mesh(mesh_index);
    if (gm == nullptr || gm->lods.empty()) return refuse("the mesh has nothing uploaded");
    b.layout = gm->layout;
    b.instance_count = 1;
    if (passes_covered_ && program_reads_covered(b.program)) b.debug_group |= kCoveredStages;  // the form the frames have
    b.debug_group = static_cast<StageGroup>((b.debug_group & ~(kNoClipmapStages | kLightStages | kNoPenumbraStages)) | passes_forms_);
    const r::PipelineHandle pipe = target_pipeline(b, full_screen, device_.texture_desc(dst_handle).format);
    if (!pipe.valid()) return refuse("the shader of material " + std::to_string(material) + " (" + b.shader + ") has no pipeline for a texture");

    // the records and the frame's buffers this draw reads
    if (!material_draw_zero_.valid()) {
        r::BufferDesc bd;
        bd.size = 65536;
        bd.usage = r::BufferUsage::Storage | r::BufferUsage::Constant;
        bd.name = "material-draw-zero";
        const std::vector<std::uint8_t> zero(static_cast<std::size_t>(bd.size), 0);
        material_draw_zero_ = r::create_drawn_buffer(device_, bd, zero);
        if (!material_draw_zero_.valid()) return refuse("the empty light buffer did not allocate");
    }
    materials_->compose_form_globals();
    const r::BufferHandle materials = materials_->buffer();
    material_constants_ = low_profile_ ? materials_->constant_buffer() : r::BufferHandle{};
    (void)materials_->terrain_layer_buffer();
    (void)materials_->extension_buffer();
    const r::BufferHandle graph_properties = materials_->graph_property_buffer();
    const r::BufferHandle graph_globals = materials_->graph_global_buffer();
    const std::vector<float> block = target_camera_block(view_projection, dst_w, dst_h);
    const r::BufferHandle camera = frame_buffer(std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t*>(block.data()), block.size() * 4), r::BufferUsage::Constant, "material-draw-camera");
    // one visible entry (record at byte 16, no motion) and its instance record
    std::uint8_t instance_bytes[16 + sizeof(GpuInstance)] = {};
    const std::uint32_t entry[2] = {1u | 0x40000000u, 0u};
    std::memcpy(instance_bytes, entry, sizeof entry);
    GpuInstance gi{};
    std::memcpy(gi.world, world.m, 64);
    std::memcpy(gi.prev_world, world.m, 64);
    const Mat4 nit = world.inverse().transposed();
    std::memcpy(gi.world_inverse_transpose, nit.m, 64);
    gi.material = MaterialStore::gpu_index(index);
    gi.layers = 1;
    world_bounds(world, *gm, gi.bounds_min, gi.bounds_max);
    std::memcpy(instance_bytes + 16, &gi, sizeof gi);
    const r::BufferHandle instances = frame_buffer(instance_bytes, r::BufferUsage::Storage, "material-draw-instance");
    submit_uploads();
    const MaterialBuffers buffers{camera, instances, materials, material_draw_zero_, material_draw_zero_, material_draw_zero_, material_draw_zero_, material_draw_zero_, material_draw_zero_, graph_properties, graph_globals};

    if (!texture_draw_graph_) texture_draw_graph_ = std::make_unique<rg::Graph>(device_);
    rg::Graph& graph = *texture_draw_graph_;
    std::uint64_t last[3];
    for (int q = 0; q < 3; ++q) last[q] = graph.submitted(static_cast<r::QueueType>(q));
    graph.begin();
    for (int q = 0; q < 3; ++q) if (last[q] != 0) graph.wait_for(static_cast<r::QueueType>(q), last[q]);
    wait_for_cameras(graph);
    const rg::TextureId dst_id = graph.import_texture(dst_handle, dst_state, "material-draw-target");
    rg::TextureId src_id;
    if (src_handle.valid()) src_id = graph.import_texture(src_handle, src_state, "material-draw-source");
    rg::PassDesc pass;
    pass.name = "material-draw";
    rg::PassAttachment att;
    att.texture = dst_id;
    att.store = r::StoreOp::Store;
    att.load = clear ? r::LoadOp::Clear : r::LoadOp::Load;
    if (clear) {
        const float a = std::clamp(clear_color.a, 0.0f, 1.0f);
        att.clear[0] = clear_color.r * a; att.clear[1] = clear_color.g * a; att.clear[2] = clear_color.b * a; att.clear[3] = a;
    }
    pass.colors = {att};
    if (src_id.valid()) pass.reads.push_back(rg::ResourceUse{src_id, rg::Access::ShaderRead});
    // a texture slots device binds only declared global textures: the camera block's that live outside the graph
    const std::vector<r::TextureHandle> slot_reads = camera_slot_reads("jage/bayer-8");
    const bool water = program_is_water(b.program);
    const GpuLod& lod = gm->lods[0];
    const std::uint32_t scene_sampler = sampler_index(true, false);
    pass.execute = [this, b, pipe, buffers, dst_w, dst_h, water, lod, slot_reads, scene_sampler](rg::PassContext& ctx) {
        if (!slot_reads.empty()) ctx.list.use_resources(slot_reads, {});
        ctx.list.set_viewport(r::Viewport{0, 0, static_cast<float>(dst_w), static_cast<float>(dst_h), 0, 1});
        ctx.list.set_scissor(r::Rect{0, 0, dst_w, dst_h});
        BindlessWindowTracker windows(ctx.list, nullptr);
        windows.use(b.window);
        ctx.list.set_pipeline(pipe);
        bind_material_buffers(ctx.list, b.program, b.variant, MaterialPass::Forward, buffers, b.debug_group);
        bind_material_record(ctx.list, b.program, b.variant, MaterialPass::Forward, b.material, b.debug_group);
        bind_mesh_streams(ctx.list, b, lod);
        const GpuDrawPush push{0u, 0xFFFFFFFFu, 0u, 0u, water ? b.record : MaterialStore::gpu_index(b.material), 0xFFFFFFFFu, 0xFFFFFFFFu, scene_sampler, 0xFFFFFFFFu, 0u, kNoGraphInstanceBase, 1u};
        ctx.list.push_constants(push_bytes(push));
        ctx.list.draw_indexed(lod.index_count, 1, 0, 0, 0);
    };
    (void)graph.add_pass(std::move(pass));
    if (dst_rt != nullptr) record_render_texture_mips(graph, dst_id);
    graph.export_resource(dst_id, r::ResourceState::ShaderRead);
    if (src_id.valid()) graph.export_resource(src_id, r::ResourceState::ShaderRead);
    if (!graph.compile()) return refuse("render graph compile failed");
    graph.execute();
    if (dst_rt != nullptr) {
        dst_rt->state = r::ResourceState::ShaderRead;
        dst_rt->revision = ++draw_revision_;
    } else {
        dst_runtime->state = r::ResourceState::ShaderRead;
        dst_runtime->draw_revision = ++draw_revision_;
    }
    if (src_rt != nullptr) src_rt->state = r::ResourceState::ShaderRead;
    if (src_drawn != nullptr) src_drawn->state = r::ResourceState::ShaderRead;
    for (int q = 0; q < 3; ++q) {
        const auto qt = static_cast<r::QueueType>(q);
        const std::uint64_t val = graph.submitted(qt);
        if (val != 0) {
            order_after(qt, val);
            camera_submitted_[q] = std::max(camera_submitted_[q], val);
        }
    }
    ++material_draws_;
    return true;
}

core::json::Value material_draw_api_json() {
    auto arr = [](std::initializer_list<const char*> items) {
        core::json::Array a;
        for (const char* s : items) a.emplace_back(std::string(s));
        return core::json::Value(std::move(a));
    };
    core::json::Object o;
    o.emplace_back("operations", arr({"blit", "draw_mesh"}));
    o.emplace_back("main_textures", arr({"_BlitTexture", "_MainTex", "_BaseMap"}));
    o.emplace_back("passes", arr({"0", "-1"}));
    o.emplace_back("targets", arr({"RuntimeTexture", "RenderTexture"}));
    o.emplace_back("abi_functions", arr({"texture_blit_material", "texture_draw_mesh"}));
    o.emplace_back("csharp", arr({"Images.Blit(Texture? source, RenderTexture destination, Material material, int pass = 0)", "Images.DrawMesh(RenderTexture destination, Mesh mesh, Material material, Matrix4x4 matrix, Matrix4x4 viewProjection)"}));
    o.emplace_back("scenes", arr({"blit", "graph", "procedural", "ping-pong", "mesh"}));
    return core::json::Value(std::move(o));
}

namespace {

int cmd_material_draw(std::span<const std::string_view> args) {
    if (const auto part = core::command_part("material-draw", args)) return part(args);
    static constexpr const char* kUsage = "usage: jage material-draw api [--json]\n";
    if (args.empty()) { std::printf("%s", kUsage); return 2; }
    if (args[0] == "api") {
        const bool as_json = args.size() > 1 && args[1] == "--json";
        if (as_json) { std::printf("%s\n", core::json::write(material_draw_api_json()).c_str()); return 0; }
        std::printf("operations: blit, draw_mesh\n"
                    "main textures: _BlitTexture, _MainTex, _BaseMap\n"
                    "passes: 0, -1\n"
                    "targets: RuntimeTexture, RenderTexture\n"
                    "abi: texture_blit_material, texture_draw_mesh\n"
                    "csharp: Images.Blit(source, destination, material, pass), Images.DrawMesh(destination, mesh, material, matrix, viewProjection)\n");
        return 0;
    }
    std::printf("%s", kUsage);
    return 2;
}
}  // namespace

}  // namespace jage::renderer

JAGE_COMMAND("material-draw", "renderer",
             "list the material-draw API", "api [--json]",
             &jage::renderer::cmd_material_draw, None,
             {.flags = "json"});
