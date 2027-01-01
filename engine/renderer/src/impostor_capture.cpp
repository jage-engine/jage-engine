// source: own, manual 15 "Impostors"
#include "jage/renderer/impostor.hpp"
#include "camera_block.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <limits>
#include <map>
#include <memory>
#include <string>
#include <tuple>
#include <utility>
#include <vector>

#include "jage/assets/assets.hpp"
#include "jage/core/diagnostics.hpp"
#include "jage/core/profiler.hpp"
#include "jage/core/saturate.hpp"
#include "jage/platform/time.hpp"
#include "jage/renderer/camera.hpp"
#include "jage/renderer/gpu.hpp"
#include "jage/renderer/math.hpp"
#include "jage/renderer/renderer.hpp"
#include "jage/shadergraph/codegen.hpp"
#include "jage/shadergraph/library.hpp"
#include "jage/shadergraph/tools.hpp"
#include "shader_internal.hpp"

namespace jage::renderer {
namespace r = rhi;

namespace {

constexpr std::uint32_t kCaptureTargets = 8;
constexpr std::size_t kCameraStride = (sizeof(CameraBlock) + 255) / 256 * 256;

struct CapturePush {
    std::uint32_t instance_base;
    std::uint32_t ssao;
    std::uint32_t ssao_sampler;
    std::uint32_t pad1;
    std::uint32_t material;
    std::uint32_t depth;
    std::uint32_t opaque;
    std::uint32_t scene_sampler;
    std::uint32_t draw_base;
    std::uint32_t draw_stride;
    std::uint32_t graph_instance_base;
    std::uint32_t samples;
};

constexpr r::VertexAttribute kCaptureMeshAttributes[] = {
    {0, r::VertexFormat::Float3, 0, 0, "POSITION", 0},
    {1, r::VertexFormat::Float3, 12, 0, "NORMAL", 0},
    {2, r::VertexFormat::Float4, 24, 0, "TANGENT", 0},
    {3, r::VertexFormat::Float2, 40, 0, "TEXCOORD", 0},
    {4, r::VertexFormat::Float2, 48, 0, "TEXCOORD", 1},
    {5, r::VertexFormat::UByte4Norm, 56, 0, "COLOR", 0},
};
constexpr r::VertexAttribute kCaptureMeshUv23Attributes[] = {
    {0, r::VertexFormat::Float3, 0, 0, "POSITION", 0},
    {1, r::VertexFormat::Float3, 12, 0, "NORMAL", 0},
    {2, r::VertexFormat::Float4, 24, 0, "TANGENT", 0},
    {3, r::VertexFormat::Float2, 40, 0, "TEXCOORD", 0},
    {4, r::VertexFormat::Float2, 48, 0, "TEXCOORD", 1},
    {5, r::VertexFormat::UByte4Norm, 56, 0, "COLOR", 0},
    {6, r::VertexFormat::Float2, 0, 1, "TEXCOORD", 2},
    {7, r::VertexFormat::Float2, 8, 1, "TEXCOORD", 3},
};

float half_to_float(std::uint16_t h) noexcept {
    const std::uint32_t sign = static_cast<std::uint32_t>(h & 0x8000u) << 16;
    const std::uint32_t exp = (h >> 10) & 0x1Fu;
    const std::uint32_t mant = h & 0x03FFu;
    std::uint32_t bits = 0;
    if (exp == 0) {
        if (mant == 0) {
            bits = sign;
        } else {
            std::uint32_t m = mant;
            std::uint32_t e = 127u - 14u;
            while ((m & 0x0400u) == 0) { m <<= 1; --e; }
            bits = sign | (e << 23) | ((m & 0x03FFu) << 13);
        }
    } else if (exp == 31u) {
        bits = sign | 0x7F800000u | (mant << 13);
    } else {
        bits = sign | ((exp + (127u - 15u)) << 23) | (mant << 13);
    }
    float out = 0.0f;
    std::memcpy(&out, &bits, 4);
    return out;
}

std::uint8_t unorm8_clamped(float v) noexcept {
    const float c = std::clamp(v, 0.0f, 1.0f);
    return static_cast<std::uint8_t>(core::saturate_cast<std::uint32_t>(std::floor(c * 255.0f + 0.5f)));
}

std::uint8_t depth_code_of(float d_norm) noexcept {
    const float c = std::clamp(d_norm, 0.0f, 1.0f);
    return static_cast<std::uint8_t>(1u + core::saturate_cast<std::uint32_t>(std::floor(c * 254.0f + 0.5f)));
}

float luma(float r0, float g0, float b0) noexcept {
    return 0.2126f * r0 + 0.7152f * g0 + 0.0722f * b0;
}

void fill_capture_camera(CameraBlock& cam, const assets::Vec3& centre, float radius,
                         const assets::Vec3& dir, const assets::Vec3& right, const assets::Vec3& up,
                         float crop_x, float crop_y, std::uint32_t width, std::uint32_t height) noexcept {
    std::memset(&cam, 0, sizeof cam);
    const float dist = 2.0f * radius;
    const float eye_x = centre.x + dir.x * dist;
    const float eye_y = centre.y + dir.y * dist;
    const float eye_z = centre.z + dir.z * dist;
    Mat4 cam_world = Mat4::identity();
    cam_world.m[0] = right.x; cam_world.m[1] = right.y; cam_world.m[2] = right.z; cam_world.m[3] = 0.0f;
    cam_world.m[4] = up.x;    cam_world.m[5] = up.y;    cam_world.m[6] = up.z;    cam_world.m[7] = 0.0f;
    cam_world.m[8] = dir.x;   cam_world.m[9] = dir.y;   cam_world.m[10] = dir.z;  cam_world.m[11] = 0.0f;
    cam_world.m[12] = eye_x;  cam_world.m[13] = eye_y;  cam_world.m[14] = eye_z;  cam_world.m[15] = 1.0f;
    const Mat4 view = cam_world.inverse_rigid();
    const float near_p = 0.5f * radius;
    const float far_p = 3.5f * radius;
    const Mat4 proj = Mat4::orthographic(radius * crop_x, radius * crop_y, near_p, far_p);
    const Mat4 vp = proj * view;
    std::memcpy(cam.view, view.m, 64);
    std::memcpy(cam.projection, proj.m, 64);
    std::memcpy(cam.view_projection, vp.m, 64);
    std::memcpy(cam.prev_view_projection, vp.m, 64);
    cam.position[0] = eye_x; cam.position[1] = eye_y; cam.position[2] = eye_z; cam.position[3] = 1.0f;
    cam.viewport[0] = static_cast<float>(width);
    cam.viewport[1] = static_cast<float>(height);
    cam.viewport[2] = near_p;
    cam.viewport[3] = far_p;
    cam.layers = 0xFFFFFFFFu;
    cam.shadow_atlas = r::kInvalidBindless;
    cam.dither_texture = r::kInvalidBindless;
    cam.env_sh = r::kInvalidBindless;
    cam.env_reflection = r::kInvalidBindless;
    cam.probe_atlas = r::kInvalidBindless;
    cam.decal_dbuffer[0] = cam.decal_dbuffer[1] = cam.decal_dbuffer[2] = r::kInvalidBindless;
    cam.fog_sky_view = r::kInvalidBindless;
    cam.contact_shadows = ContactShadowCameraBlock{};
    cam.gather[0] = cam.reflections[0] = cam.reflections_glass[0] = r::kInvalidBindless;
    cam.reflections_glass[3] = 1u;  // the bake supplies a forward orthographic projection
}

}  // namespace

bool Renderer::capture_impostor(std::span<const ImpostorCapturePart> parts, const assets::ImpostorSettings& settings,
                                assets::ImpostorBlob& out, std::string& error, std::vector<std::string>* issues, const ImpostorPace* pace) {
    JAGE_PROFILE_ZONE("impostor-capture", "renderer");
    if (device_.capabilities().backend == r::Backend::Null) { error = "a capture needs a graphics device (Metal, D3D12 or Vulkan)"; return false; }
    if (device_.capabilities().binding == r::BindingModel::TextureSlots) {
        error = "impostor GPU capture runs on Metal, D3D12 and Vulkan; OpenGL ES binds pre-captured packs";
        return false;
    }
    if (!assets::valid_impostor_settings(settings, error)) return false;
    if (parts.empty()) { error = "impostor capture needs at least one part"; return false; }
    const DeviceWatch watch(device_);

    std::vector<assets::ImpostorPart> geom_parts;
    geom_parts.reserve(parts.size());
    for (const ImpostorCapturePart& p : parts) {
        assets::ImpostorPart ap;
        ap.mesh = p.mesh;
        geom_parts.push_back(std::move(ap));
    }
    float center_f[3] = {};
    float radius = 0.0f;
    if (!assets::impostor_bounding_sphere(geom_parts, center_f, radius)) {
        error = "impostor capture: parts hold no vertices";
        return false;
    }
    std::uint32_t fw = settings.frame_size, fh = settings.frame_size;
    assets::impostor_frame_crop(geom_parts, settings, center_f, radius, fw, fh);
    const std::uint32_t ss = settings.supersample;
    const std::uint32_t side_w = fw * ss;
    const std::uint32_t side_h = fh * ss;
    const std::uint32_t aw = settings.frames * fw;
    const std::uint32_t ah = settings.frames * fh;
    const float crop_x = static_cast<float>(fw) / static_cast<float>(settings.frame_size);
    const float crop_y = static_cast<float>(fh) / static_cast<float>(settings.frame_size);

    // Prepare meshes, compiled capture shaders and pipelines for every part.
    struct CompiledStagePair {
        Shader vs, fs;
        bool uv23 = false;
    };
    struct GpuPart {
        r::BufferHandle vb, uv23_vb, ib;
        std::uint32_t index_count = 0;
        std::uint32_t material = 0;
        std::uint32_t window = 0;
        r::PipelineHandle pipeline;
        const CompiledStagePair* stages = nullptr;
    };
    std::map<std::pair<std::string, bool>, std::unique_ptr<CompiledStagePair>> stage_cache;
    std::map<std::tuple<std::string, bool, int>, r::PipelineHandle> pipe_cache;
    std::vector<GpuPart> gpu_parts;
    gpu_parts.reserve(parts.size());

    auto cleanup_parts = [&]() {
        for (const GpuPart& gp : gpu_parts) {
            if (gp.vb.valid()) device_.destroy(gp.vb);
            if (gp.uv23_vb.valid()) device_.destroy(gp.uv23_vb);
            if (gp.ib.valid()) device_.destroy(gp.ib);
        }
        for (const auto& [k, p] : pipe_cache) if (p.valid()) device_.destroy(p);
    };

    bool any_pos_block = false, any_globals = false, any_scene_depth = false, any_scene_color = false;
    float bounds_lo[3] = {std::numeric_limits<float>::max(), std::numeric_limits<float>::max(), std::numeric_limits<float>::max()};
    float bounds_hi[3] = {std::numeric_limits<float>::lowest(), std::numeric_limits<float>::lowest(), std::numeric_limits<float>::lowest()};

    for (const ImpostorCapturePart& part : parts) {
        if (part.mesh.positions.empty() || part.mesh.indices.size() < 3) continue;
        for (const assets::Vec3& v : part.mesh.positions) {
            bounds_lo[0] = std::min(bounds_lo[0], v.x); bounds_lo[1] = std::min(bounds_lo[1], v.y); bounds_lo[2] = std::min(bounds_lo[2], v.z);
            bounds_hi[0] = std::max(bounds_hi[0], v.x); bounds_hi[1] = std::max(bounds_hi[1], v.y); bounds_hi[2] = std::max(bounds_hi[2], v.z);
        }
        const GpuMaterial* rec = materials_->record(part.material);
        if (rec == nullptr) { cleanup_parts(); error = "impostor capture: invalid material handle"; return false; }
        const std::string shader_name(materials_->shader_of(part.material));
        const bool graph = is_graph_shader(shader_name);
        std::string source_file = "lit.slang";
        bool uv23 = false;
        std::vector<std::string> disabled_warnings;
        if (graph) {
            const MaterialStore::GraphShader* gs = materials_->graph_shader(shader_name);
            if (gs == nullptr) { cleanup_parts(); error = "impostor capture: shader graph " + shader_name + " is not registered"; return false; }
            if (gs->domain != shadergraph::ShaderDomain::Mesh) {
                cleanup_parts();
                error = "impostor capture: " + shader_name + " is a terrain shader graph, not a mesh shader";
                return false;
            }
            source_file = gs->source_path;
            uv23 = (gs->requirements & shadergraph::kNeedsUv23) != 0u;
            disabled_warnings = shadergraph::generated_disabled_warnings();
            if ((gs->requirements & shadergraph::kNeedsGlobals) != 0u) any_globals = true;
            if ((gs->requirements & shadergraph::kNeedsSceneDepth) != 0u) any_scene_depth = true;
            if ((gs->requirements & shadergraph::kNeedsSceneColor) != 0u) any_scene_color = true;
        } else if (program_of(shader_name) != kLitProgram) {
            cleanup_parts();
            error = "impostor capture: unsupported shader " + shader_name + " beside shader graph parts";
            return false;
        }
        if (part.has_position_block) any_pos_block = true;
        if (part.has_globals) any_globals = true;
        if (part.has_scene_depth) any_scene_depth = true;
        if (part.has_scene_color) any_scene_color = true;

        const auto skey = std::make_pair(source_file, uv23);
        auto sit = stage_cache.find(skey);
        if (sit == stage_cache.end()) {
            auto pair = std::make_unique<CompiledStagePair>();
            pair->uv23 = uv23;
            std::vector<std::string> defs{"JAGE_IMPOSTOR_CAPTURE=1"};
            if (uv23) defs.emplace_back("JAGE_GRAPH_UV23=1");
            std::string serr;
            if (!build_shader(device_, source_file, "vsImpostorCapture", r::ShaderStage::Vertex, defs, disabled_warnings, pair->vs, serr) ||
                !build_shader(device_, source_file, "fsImpostorCapture", r::ShaderStage::Fragment, defs, disabled_warnings, pair->fs, serr)) {
                cleanup_parts();
                error = "impostor capture compile failed for " + source_file + ": " + serr;
                return false;
            }
            sit = stage_cache.emplace(skey, std::move(pair)).first;
        }
        const CompiledStagePair* stages = sit->second.get();
        const bool dbl = part.double_sided || (rec->flags & kDoubleSided) != 0u || materials_->double_sided(part.material);
        const r::CullMode cull = dbl ? r::CullMode::None : r::CullMode::Back;
        const auto pkey = std::make_tuple(source_file, uv23, static_cast<int>(cull));
        auto pit = pipe_cache.find(pkey);
        if (pit == pipe_cache.end()) {
            r::GraphicsPipelineDesc pd;
            pd.vertex = stages->vs.object.get();
            pd.fragment = stages->fs.object.get();
            static constexpr r::VertexBufferLayout kCaptureMeshBuffers[] = {{sizeof(GpuVertex), false}};
            static constexpr r::VertexBufferLayout kCaptureMeshUv23Buffers[] = {{sizeof(GpuVertex), false}, {sizeof(GpuUv23), false}};
            if (uv23) {
                pd.attributes = kCaptureMeshUv23Attributes;
                pd.vertex_buffers = kCaptureMeshUv23Buffers;
            } else {
                pd.attributes = kCaptureMeshAttributes;
                pd.vertex_buffers = kCaptureMeshBuffers;
            }
            pd.raster.cull = cull;
            pd.raster.front = r::FrontFace::CounterClockwise;
            pd.color_count = kCaptureTargets;
            pd.color_formats[0] = r::Format::RGBA16Float;
            pd.color_formats[1] = r::Format::RGBA16Float;
            pd.color_formats[2] = r::Format::RGBA16Float;
            pd.color_formats[3] = r::Format::RGBA16Float;
            pd.color_formats[4] = r::Format::RGBA32Float;
            pd.color_formats[5] = r::Format::RGBA32Float;
            pd.color_formats[6] = r::Format::RGBA32Float;
            pd.color_formats[7] = r::Format::RGBA32Float;
            pd.depth_format = r::Format::D32Float;
            pd.depth.test = true;
            pd.depth.write = true;
            pd.depth.compare = r::CompareOp::LessEqual;
            const r::PipelineHandle ph = device_.create_graphics_pipeline(pd);
            if (!ph.valid()) { cleanup_parts(); error = "impostor capture: pipeline creation failed for " + source_file; return false; }
            pit = pipe_cache.emplace(pkey, ph).first;
        }

        const std::vector<GpuVertex> verts = MeshStore::interleave(part.mesh);
        GpuPart gp;
        gp.material = part.material;
        gp.window = materials_->window(part.material);
        gp.pipeline = pit->second;
        gp.stages = stages;
        gp.index_count = static_cast<std::uint32_t>(part.mesh.indices.size());
        {
            r::BufferDesc bd;
            bd.size = verts.size() * sizeof(GpuVertex);
            bd.usage = r::BufferUsage::Vertex;
            bd.memory = r::MemoryKind::Upload;
            bd.name = "impostor-capture-vb";
            gp.vb = device_.create_buffer(bd, std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t*>(verts.data()), static_cast<std::size_t>(bd.size)));
        }
        if (uv23) {
            const std::vector<GpuUv23> extra = MeshStore::interleave_uv23(part.mesh);
            r::BufferDesc bd;
            bd.size = extra.size() * sizeof(GpuUv23);
            bd.usage = r::BufferUsage::Vertex;
            bd.memory = r::MemoryKind::Upload;
            bd.name = "impostor-capture-uv23";
            gp.uv23_vb = device_.create_buffer(bd, std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t*>(extra.data()), static_cast<std::size_t>(bd.size)));
        }
        {
            r::BufferDesc bd;
            bd.size = part.mesh.indices.size() * sizeof(std::uint32_t);
            bd.usage = r::BufferUsage::Index;
            bd.memory = r::MemoryKind::Upload;
            bd.name = "impostor-capture-ib";
            gp.ib = device_.create_buffer(bd, std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t*>(part.mesh.indices.data()), static_cast<std::size_t>(bd.size)));
        }
        if (!gp.vb.valid() || !gp.ib.valid() || (uv23 && !gp.uv23_vb.valid())) {
            cleanup_parts();
            error = "impostor capture: vertex or index buffer allocation failed";
            return false;
        }
        gpu_parts.push_back(gp);
    }

    if (gpu_parts.empty()) { cleanup_parts(); error = "impostor capture: no drawable triangles"; return false; }

    // Upload live material records, graph properties, globals and textures.
    materials_->compose_form_globals();
    const r::BufferHandle mat_buf = materials_->buffer();
    const r::BufferHandle terrain_layers_buf = materials_->terrain_layer_buffer();
    const r::BufferHandle ext_buf = materials_->extension_buffer();
    const r::BufferHandle graph_prop_buf = materials_->graph_property_buffer();
    const r::BufferHandle graph_glob_buf = materials_->graph_global_buffer();
    submit_uploads();

    // Shared dummy zero buffer (lights/clusters/shadows/probes/draw), identity instance buffer, one view's camera, 8 targets + depth, and its readback buffer.
    r::BufferHandle zero_buf, inst_buf, cam_buf, readback_buf;
    r::TextureHandle color_tex[kCaptureTargets] = {};
    r::TextureHandle depth_tex;
    auto cleanup_all = [&]() {
        for (std::uint32_t i = 0; i < kCaptureTargets; ++i) if (color_tex[i].valid()) device_.destroy(color_tex[i]);
        if (depth_tex.valid()) device_.destroy(depth_tex);
        if (readback_buf.valid()) device_.destroy(readback_buf);
        if (cam_buf.valid()) device_.destroy(cam_buf);
        if (inst_buf.valid()) device_.destroy(inst_buf);
        if (zero_buf.valid()) device_.destroy(zero_buf);
        cleanup_parts();
    };

    {
        r::BufferDesc bd;
        bd.size = 4096;
        bd.usage = r::BufferUsage::Storage | r::BufferUsage::Constant;
        bd.memory = r::MemoryKind::Upload;
        bd.name = "impostor-capture-zero";
        const std::vector<std::uint8_t> zeros(4096, 0);
        zero_buf = device_.create_buffer(bd, zeros);
    }
    {
        std::uint8_t inst_bytes[16 + sizeof(GpuInstance)] = {};
        const std::uint32_t hdr[2] = {1u | 0x40000000u, 0u};
        std::memcpy(inst_bytes, hdr, sizeof hdr);
        GpuInstance gi{};
        const Mat4 id = Mat4::identity();
        std::memcpy(gi.world, id.m, 64);
        std::memcpy(gi.prev_world, id.m, 64);
        std::memcpy(gi.world_inverse_transpose, id.m, 64);
        gi.layers = 0xFFFFFFFFu;
        gi.bounds_min[0] = bounds_lo[0]; gi.bounds_min[1] = bounds_lo[1]; gi.bounds_min[2] = bounds_lo[2]; gi.bounds_min[3] = 0.0f;
        gi.bounds_max[0] = bounds_hi[0]; gi.bounds_max[1] = bounds_hi[1]; gi.bounds_max[2] = bounds_hi[2]; gi.bounds_max[3] = 0.0f;
        std::memcpy(inst_bytes + 16, &gi, sizeof gi);
        r::BufferDesc bd;
        bd.size = sizeof inst_bytes;
        bd.usage = r::BufferUsage::Storage;
        bd.memory = r::MemoryKind::Upload;
        bd.name = "impostor-capture-instance";
        inst_buf = device_.create_buffer(bd, inst_bytes);
    }
    {
        r::BufferDesc bd;
        bd.size = kCameraStride;
        bd.usage = r::BufferUsage::Constant;
        bd.memory = r::MemoryKind::Upload;
        bd.name = "impostor-capture-cameras";
        cam_buf = device_.create_buffer(bd);
    }

    const r::Format target_formats[kCaptureTargets] = {
        r::Format::RGBA16Float, r::Format::RGBA16Float, r::Format::RGBA16Float, r::Format::RGBA16Float,
        r::Format::RGBA32Float, r::Format::RGBA32Float, r::Format::RGBA32Float, r::Format::RGBA32Float,
    };
    const std::uint32_t target_bpp[kCaptureTargets] = {8, 8, 8, 8, 16, 16, 16, 16};
    std::uint32_t target_pitch[kCaptureTargets] = {};
    std::uint64_t target_off[kCaptureTargets] = {};
    std::uint64_t frame_rb_bytes = 0;
    for (std::uint32_t i = 0; i < kCaptureTargets; ++i) {
        r::TextureDesc td;
        td.width = side_w; td.height = side_h;
        td.format = target_formats[i];
        td.usage = r::TextureUsage::RenderTarget | r::TextureUsage::CopySource;
        td.name = "impostor-capture-target";
        color_tex[i] = device_.create_texture(td);
        if (!color_tex[i].valid()) { cleanup_all(); error = "impostor capture: color target allocation failed"; return false; }
        target_pitch[i] = r::texture_copy_pitch(side_w * target_bpp[i]);
        target_off[i] = frame_rb_bytes;
        frame_rb_bytes += static_cast<std::uint64_t>(target_pitch[i]) * side_h;
        frame_rb_bytes = (frame_rb_bytes + 255ull) & ~255ull;
    }
    {
        r::TextureDesc td;
        td.width = side_w; td.height = side_h;
        td.format = r::Format::D32Float;
        td.usage = r::TextureUsage::DepthStencil;
        td.name = "impostor-capture-depth";
        depth_tex = device_.create_texture(td);
    }
    {
        r::BufferDesc bd;
        bd.size = frame_rb_bytes;
        bd.usage = r::BufferUsage::CopyDest;
        bd.memory = r::MemoryKind::Readback;
        bd.name = "impostor-capture-readback";
        readback_buf = device_.create_buffer(bd);
    }
    if (!zero_buf.valid() || !inst_buf.valid() || !cam_buf.valid() || !depth_tex.valid() || !readback_buf.valid()) {
        cleanup_all();
        error = "impostor capture: temporary GPU resource allocation failed";
        return false;
    }

    assets::ImpostorBlob blob;
    blob.settings = settings;
    blob.frame_width = fw;
    blob.frame_height = fh;
    blob.atlas_width = aw;
    blob.atlas_height = ah;
    blob.atlas_size = std::max(aw, ah);
    blob.center[0] = center_f[0]; blob.center[1] = center_f[1]; blob.center[2] = center_f[2];
    blob.radius = radius;
    const std::size_t total_texels = static_cast<std::size_t>(aw) * ah;
    blob.albedo.assign(total_texels * 4, 0);
    blob.normal.assign(total_texels * 4, 0);
    blob.depth.assign(total_texels, 0);
    std::vector<std::uint8_t> full_surface(total_texels * 4, 0);
    std::vector<float> raw_emission(total_texels * 3, 0.0f);
    std::vector<float> raw_t(total_texels, 0.0f);
    std::vector<float> raw_spec(total_texels * 3, 0.0f);
    std::vector<float> raw_met(total_texels, 0.0f);
    std::vector<std::uint8_t> is_spec_texel(total_texels, 0);
    bool any_specular_workflow = false;

    float max_emission = 0.0f;
    float max_t = 0.0f;
    double sum_d[3] = {}, sum_alb[3] = {};
    double sum_luma_d = 0.0, sum_luma_alb = 0.0;
    double trans_arg_sum[5] = {};
    float trans_arg_min[5] = {std::numeric_limits<float>::max(), std::numeric_limits<float>::max(), std::numeric_limits<float>::max(), std::numeric_limits<float>::max(), std::numeric_limits<float>::max()};
    float trans_arg_max[5] = {std::numeric_limits<float>::lowest(), std::numeric_limits<float>::lowest(), std::numeric_limits<float>::lowest(), std::numeric_limits<float>::lowest(), std::numeric_limits<float>::lowest()};
    std::uint64_t trans_texels = 0;
    double tb_arg_sum[4] = {};
    std::uint64_t tb_texels = 0;
    std::uint32_t seen_capture_flags = 0;
    double sum_sky[3] = {}, sum_sky_leaf[3] = {}, sum_sky_all[3] = {}, sky_side = 0.0;
    std::uint32_t covered_texels = 0;

    const assets::Vec3 centre_v{center_f[0], center_f[1], center_f[2]};
    r::CommandList* cmd = device_.create_command_list(r::QueueType::Graphics, "impostor-capture");
    if (cmd == nullptr) { cleanup_all(); error = "impostor capture: command list creation failed"; return false; }

    bool first_frame_ever = true;
    const std::uint32_t scene_sampler = sampler_index(true, false);

    auto bind_stage_buffers = [&](const Shader& s) {
        for (const r::ShaderBinding& b : s.bindings) {
            r::BufferHandle buf;
            if (b.name == "gCamera") buf = cam_buf;
            else if (b.name == "gInstances") buf = inst_buf;
            else if (b.name == "gMaterials") buf = mat_buf;
            else if (b.name == "gGraphProperties") buf = graph_prop_buf.valid() ? graph_prop_buf : zero_buf;
            else if (b.name == "gGraphGlobals") buf = graph_glob_buf.valid() ? graph_glob_buf : zero_buf;
            else if (b.name == "gTerrainLayers") buf = terrain_layers_buf.valid() ? terrain_layers_buf : zero_buf;
            else if (b.name == "gMaterialExtensions") buf = ext_buf.valid() ? ext_buf : zero_buf;
            else if (b.name == "gDrawBuffer" || b.name == "gLights" || b.name == "gClusterLights" || b.name == "gShadows" ||
                     b.name == "gProbes" || b.name == "gClusterProbes" || b.name == "gTerrainSample") buf = zero_buf;
            if (buf.valid()) cmd->set_parameter_buffer(b.kind == r::BindingKind::ConstantBuffer ? r::BindingKind::ConstantBuffer : r::BindingKind::StorageBuffer, b.slot, buf, 0);
        }
    };

    // one view a submission: a program that draws beside the capture gets the device between two of them
    for (std::uint32_t view = 0; view < settings.frames * settings.frames; ++view) {
        const std::uint32_t fx = view % settings.frames, fy = view / settings.frames;
        std::uint8_t* cam_ptr = static_cast<std::uint8_t*>(device_.map(cam_buf));
        if (cam_ptr == nullptr) { device_.destroy_command_list(cmd); cleanup_all(); error = "impostor capture: failed to map camera buffer"; return false; }
        {
            const assets::Vec3 dir = assets::impostor_frame_direction(fx, fy, settings.frames, settings.layout);
            assets::Vec3 right, up;
            assets::impostor_frame_basis(dir, right, up);
            CameraBlock cam{};
            fill_capture_camera(cam, centre_v, radius, dir, right, up, crop_x, crop_y, side_w, side_h);
            std::memcpy(cam_ptr, &cam, sizeof cam);
        }
        device_.unmap(cam_buf);

        cmd->begin();
        {
            std::array<r::TextureBarrier, kCaptureTargets + 1> pre{};
            for (std::uint32_t i = 0; i < kCaptureTargets; ++i) {
                pre[i] = r::TextureBarrier{color_tex[i], first_frame_ever ? r::ResourceState::Undefined : r::ResourceState::CopySource, r::ResourceState::RenderTarget};
            }
            pre[kCaptureTargets] = r::TextureBarrier{depth_tex, first_frame_ever ? r::ResourceState::Undefined : r::ResourceState::DepthWrite, r::ResourceState::DepthWrite};
            cmd->barrier(std::span<const r::TextureBarrier>(pre.data(), first_frame_ever ? kCaptureTargets + 1 : kCaptureTargets), {});
            first_frame_ever = false;

            r::RenderPassDesc rp;
            rp.name = "impostor-capture-frame";
            rp.color_count = kCaptureTargets;
            for (std::uint32_t i = 0; i < kCaptureTargets; ++i) {
                rp.colors[i].texture = color_tex[i];
                rp.colors[i].load = r::LoadOp::Clear;
                rp.colors[i].store = r::StoreOp::Store;
                rp.colors[i].clear[0] = (i == 4u) ? -1.0f : 0.0f;
                rp.colors[i].clear[1] = rp.colors[i].clear[2] = rp.colors[i].clear[3] = 0.0f;
            }
            rp.depth.texture = depth_tex;
            rp.depth.load = r::LoadOp::Clear;
            rp.depth.store = r::StoreOp::DontCare;
            rp.depth.clear_depth = 1.0f;

            cmd->begin_render_pass(rp);
            cmd->set_viewport(r::Viewport{0.0f, 0.0f, static_cast<float>(side_w), static_cast<float>(side_h), 0.0f, 1.0f});
            cmd->set_scissor(r::Rect{0, 0, side_w, side_h});
            BindlessWindowTracker windows(*cmd, nullptr);
            for (const GpuPart& gp : gpu_parts) {
                windows.use(gp.window);
                cmd->set_pipeline(gp.pipeline);
                bind_stage_buffers(gp.stages->vs);
                bind_stage_buffers(gp.stages->fs);
                cmd->set_vertex_buffer(0, gp.vb, 0);
                if (gp.stages->uv23) cmd->set_vertex_buffer(1, gp.uv23_vb, 0);
                cmd->set_index_buffer(gp.ib, r::IndexType::UInt32, 0);
                const CapturePush push{0u, r::kInvalidBindless, 0u, 0u, gp.material, r::kInvalidBindless, r::kInvalidBindless, scene_sampler, 0xFFFFFFFFu, 0u, 0xFFFFFFFFu, 1u};
                cmd->push_constants(std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t*>(&push), sizeof push));
                cmd->draw_indexed(gp.index_count, 1, 0, 0, 0);
            }
            cmd->end_render_pass();

            std::array<r::TextureBarrier, kCaptureTargets> post{};
            for (std::uint32_t i = 0; i < kCaptureTargets; ++i) {
                post[i] = r::TextureBarrier{color_tex[i], r::ResourceState::RenderTarget, r::ResourceState::CopySource};
            }
            cmd->barrier(post, {});
            r::TextureRegion reg; reg.width = side_w; reg.height = side_h;
            for (std::uint32_t i = 0; i < kCaptureTargets; ++i) {
                cmd->copy_texture_to_buffer(color_tex[i], reg, readback_buf, target_off[i], target_pitch[i]);
            }
        }
        cmd->end();
        r::CommandList* lists[1] = {cmd};
        const std::int64_t submitted = platform::monotonic_ns();
        device_.wait(r::QueueType::Graphics, device_.submit(r::QueueType::Graphics, lists));
        const double view_ms = static_cast<double>(platform::monotonic_ns() - submitted) / 1e6;
        if (std::string failed = watch.failure(); !failed.empty()) { device_.destroy_command_list(cmd); cleanup_all(); error = "impostor capture: " + failed; return false; }

        const std::uint8_t* rb = static_cast<const std::uint8_t*>(device_.map(readback_buf));
        if (rb == nullptr) { device_.destroy_command_list(cmd); cleanup_all(); error = "impostor capture: failed to map readback buffer"; return false; }

        const float inv_2r = 1.0f / (2.0f * radius);
        {
            const std::uint8_t* fbase = rb;
            const std::uint32_t ox = fx * fw, oy = fy * fh;
            auto read_f16x4 = [&](std::uint32_t target, std::uint32_t sx, std::uint32_t sy, float dst[4]) {
                const std::uint8_t* p = fbase + target_off[target] + static_cast<std::size_t>(sy) * target_pitch[target] + static_cast<std::size_t>(sx) * 8u;
                std::uint16_t h[4];
                std::memcpy(h, p, 8);
                for (int c = 0; c < 4; ++c) dst[c] = half_to_float(h[c]);
            };

            auto read_f32x4 = [&](std::uint32_t target, std::uint32_t sx, std::uint32_t sy, float dst[4]) {
                const std::uint8_t* p = fbase + target_off[target] + static_cast<std::size_t>(sy) * target_pitch[target] + static_cast<std::size_t>(sx) * 16u;
                std::memcpy(dst, p, 16);
            };

            for (std::uint32_t ty = 0; ty < fh; ++ty) for (std::uint32_t tx = 0; tx < fw; ++tx) {
                double alb[3] = {}, nrm[3] = {}, occ = 0.0, emi[3] = {}, smo = 0.0, dtr[3] = {}, met = 0.0, dep = 0.0, spc[3] = {};
                double targs[5] = {}, tbargs[4] = {}, sky[3] = {};
                std::uint32_t k = 0, k_tr = 0, k_tb = 0, k_spec = 0, k_met = 0;
                for (std::uint32_t sy = 0; sy < ss; ++sy) for (std::uint32_t sx = 0; sx < ss; ++sx) {
                    const std::uint32_t px = tx * ss + sx, py = ty * ss + sy;
                    float t4[4];
                    read_f32x4(4, px, py, t4);
                    const float vz = t4[0];
                    if (!(vz > 0.0f)) continue;
                    float t0[4], t1[4], t2[4], t3[4], a0[4], a1[4], a2[4];
                    read_f16x4(0, px, py, t0);
                    if (!(t0[3] > 0.5f)) continue;
                    read_f16x4(1, px, py, t1);
                    read_f16x4(2, px, py, t2);
                    read_f16x4(3, px, py, t3);
                    read_f32x4(5, px, py, a0);
                    read_f32x4(6, px, py, a1);
                    read_f32x4(7, px, py, a2);
                    ++k;
                    for (int c = 0; c < 3; ++c) {
                        alb[c] += static_cast<double>(std::max(0.0f, t0[c]));
                        nrm[c] += static_cast<double>(t1[c]);
                        emi[c] += static_cast<double>(std::max(0.0f, t2[c]));
                        dtr[c] += static_cast<double>(std::max(0.0f, t3[c]));
                    }
                    occ += static_cast<double>(std::clamp(t1[3], 0.0f, 1.0f));
                    smo += static_cast<double>(std::clamp(t2[3], 0.0f, 1.0f));
                    if (t3[3] < -0.5f) {
                        ++k_spec;
                        for (int c = 0; c < 3; ++c) spc[c] += static_cast<double>(std::clamp(t4[1 + c], 0.0f, 1.0f));
                    } else {
                        ++k_met;
                        met += static_cast<double>(std::clamp(t3[3], 0.0f, 1.0f));
                    }
                    dep += static_cast<double>(2.0f * radius - vz);
                    if (a1[1] > 0.5f) {
                        ++k_tr;
                        targs[0] += static_cast<double>(a0[0]); targs[1] += static_cast<double>(a0[1]);
                        targs[2] += static_cast<double>(a0[2]); targs[3] += static_cast<double>(a0[3]);
                        targs[4] += static_cast<double>(a1[0]);
                    }
                    const std::uint32_t marks = core::saturate_cast<std::uint32_t>(std::floor(std::max(0.0f, a2[2]) + 0.5f));
                    if ((marks & 1u) != 0u) {
                        ++k_tb;
                        tbargs[0] += static_cast<double>(a1[2]); tbargs[1] += static_cast<double>(a1[3]);
                        tbargs[2] += static_cast<double>(a2[0]); tbargs[3] += static_cast<double>(a2[1]);
                    }
                    seen_capture_flags |= marks >> 1u;
                    std::uint32_t packed = core::saturate_cast<std::uint32_t>(std::fabs(a2[3]));
                    for (int c = 0; c < 3; ++c, packed >>= 8u) {
                        const double root = static_cast<double>(packed & 255u) / 255.0;
                        sky[c] += 4.0 * root * root;
                        sky_side += a2[3] < 0.0f ? -root * root : root * root;
                    }
                }
                const std::size_t idx = static_cast<std::size_t>(oy + ty) * aw + (ox + tx);
                const std::size_t o = idx * 4;
                if (k == 0) {
                    blob.albedo[o + 3] = 0;
                    blob.depth[idx] = 0;
                    continue;
                }
                ++covered_texels;
                const double inv = 1.0 / static_cast<double>(k);
                const float ar = static_cast<float>(alb[0] * inv), ag = static_cast<float>(alb[1] * inv), ab = static_cast<float>(alb[2] * inv);
                blob.albedo[o] = assets::linear_to_srgb8(ar);
                blob.albedo[o + 1] = assets::linear_to_srgb8(ag);
                blob.albedo[o + 2] = assets::linear_to_srgb8(ab);
                blob.albedo[o + 3] = std::max<std::uint8_t>(1, unorm8_clamped(static_cast<float>(k) / static_cast<float>(ss * ss)));
                // the mean of the samples' normals, shorter the more they differ
                for (std::size_t c = 0; c < 3; ++c) blob.normal[o + c] = unorm8_clamped(static_cast<float>(nrm[c] * inv) * 0.5f + 0.5f);
                blob.normal[o + 3] = unorm8_clamped(static_cast<float>(occ * inv));
                blob.depth[idx] = depth_code_of(0.5f + static_cast<float>(dep * inv) * inv_2r);
                if (k_spec > 0) {
                    is_spec_texel[idx] = 1;
                    any_specular_workflow = true;
                    const double ispc = 1.0 / static_cast<double>(k_spec);
                    for (int c = 0; c < 3; ++c) raw_spec[idx * 3 + static_cast<std::size_t>(c)] = static_cast<float>(spc[c] * ispc);
                } else if (k_met > 0) {
                    raw_met[idx] = static_cast<float>(met / static_cast<double>(k_met));
                }
                full_surface[o] = unorm8_clamped(raw_met[idx]);
                full_surface[o + 1] = unorm8_clamped(static_cast<float>(smo * inv));
                full_surface[o + 2] = 0;
                full_surface[o + 3] = 255;

                const float er = static_cast<float>(emi[0] * inv), eg = static_cast<float>(emi[1] * inv), eb = static_cast<float>(emi[2] * inv);
                raw_emission[idx * 3] = er; raw_emission[idx * 3 + 1] = eg; raw_emission[idx * 3 + 2] = eb;
                max_emission = std::max({max_emission, er, eg, eb});

                const float dr = static_cast<float>(dtr[0] * inv), dg = static_cast<float>(dtr[1] * inv), db = static_cast<float>(dtr[2] * inv);
                const float ld = luma(dr, dg, db);
                if (ld > 1.0f / 1024.0f) {
                    const float la = std::max(luma(ar, ag, ab), 0.02f);
                    const float tval = std::min(ld / la, 8.0f);
                    raw_t[idx] = tval;
                    sum_sky_leaf[0] += static_cast<double>(ar * tval); sum_sky_leaf[1] += static_cast<double>(ag * tval); sum_sky_leaf[2] += static_cast<double>(ab * tval);
                    max_t = std::max(max_t, tval);
                    sum_d[0] += static_cast<double>(dr); sum_d[1] += static_cast<double>(dg); sum_d[2] += static_cast<double>(db);
                    sum_alb[0] += static_cast<double>(ar); sum_alb[1] += static_cast<double>(ag); sum_alb[2] += static_cast<double>(ab);
                    sum_luma_d += static_cast<double>(ld); sum_luma_alb += static_cast<double>(la);
                    if (k_tr > 0) {
                        const double itr = 1.0 / static_cast<double>(k_tr);
                        for (int c = 0; c < 5; ++c) {
                            const float v = static_cast<float>(targs[c] * itr);
                            trans_arg_sum[c] += static_cast<double>(v);
                            trans_arg_min[c] = std::min(trans_arg_min[c], v);
                            trans_arg_max[c] = std::max(trans_arg_max[c], v);
                        }
                        ++trans_texels;
                    }
                }
                sum_sky_all[0] += static_cast<double>(ar); sum_sky_all[1] += static_cast<double>(ag); sum_sky_all[2] += static_cast<double>(ab);
                for (int c = 0; c < 3; ++c) sum_sky[c] += sky[c] * inv;
                if (k_tb > 0) {
                    const double itb = 1.0 / static_cast<double>(k_tb);
                    for (int c = 0; c < 4; ++c) tb_arg_sum[c] += tbargs[c] * itb;
                    ++tb_texels;
                }
            }
        }
        device_.unmap(readback_buf);
        assets::note_derivation_work();
        if (pace != nullptr && pace->go_on && !pace->go_on(view_ms)) { device_.destroy_command_list(cmd); cleanup_all(); error = "the capture was stopped"; return false; }
    }

    device_.wait_idle();  // a failed view is counted at the latest here
    const std::string failed = watch.failure();
    device_.destroy_command_list(cmd);
    cleanup_all();
    if (!failed.empty()) { error = "impostor capture: " + failed; return false; }
    if (covered_texels == 0) { error = "impostor capture: nothing covered a texel (every face culled or clipped)"; return false; }

    blob.covered_texels = covered_texels;
    if (max_emission > 1e-6f) {
        blob.emission_scale = max_emission;
        blob.emission.assign(total_texels * 4, 0);
        const float inv_e = 1.0f / max_emission;
        for (std::size_t i = 0; i < total_texels; ++i) {
            if (blob.depth[i] == 0) continue;
            blob.emission[i * 4] = assets::linear_to_srgb8(raw_emission[i * 3] * inv_e);
            blob.emission[i * 4 + 1] = assets::linear_to_srgb8(raw_emission[i * 3 + 1] * inv_e);
            blob.emission[i * 4 + 2] = assets::linear_to_srgb8(raw_emission[i * 3 + 2] * inv_e);
            blob.emission[i * 4 + 3] = 255;
        }
    }

    if (max_t > 0.0f && sum_luma_alb > 1e-9 && sum_luma_d > 1e-9) {
        const double avg_t = sum_luma_d / sum_luma_alb;
        for (int c = 0; c < 3; ++c) {
            blob.transmission_tint[c] = sum_alb[c] > 1e-6 ? static_cast<float>((sum_d[c] / sum_alb[c]) / avg_t) : 1.0f;
        }
        blob.transmission_scale = max_t;
        const float inv_t = 1.0f / max_t;
        for (std::size_t i = 0; i < total_texels; ++i) {
            if (raw_t[i] > 0.0f) full_surface[i * 4 + 2] = unorm8_clamped(raw_t[i] * inv_t);
        }
        if (trans_texels > 0) {
            const double inv_tr = 1.0 / static_cast<double>(trans_texels);
            bool spread = false;
            for (int c = 0; c < 5; ++c) {
                const float mean = static_cast<float>(trans_arg_sum[c] * inv_tr);
                blob.translucency[c] = mean;
                const float span = trans_arg_max[c] - trans_arg_min[c];
                if (span > std::max(0.01f, std::fabs(mean) * 0.01f)) spread = true;
            }
            if (spread && issues != nullptr) {
                issues->push_back("impostor capture: translucency arguments vary by more than 1 percent across translucent texels; using their mean");
            }
        }
    }
    // the graph's own indirect light as a share of the albedo, spread over the leaves where the capture has any
    const double* sky_over = max_t > 0.0f ? sum_sky_leaf : sum_sky_all;
    if (sum_sky[0] + sum_sky[1] + sum_sky[2] > 0.0) {
        for (int c = 0; c < 3; ++c) blob.sky_share[c] = sky_over[c] > 1e-6 ? static_cast<float>(sum_sky[c] / sky_over[c]) : 0.0f;
        blob.sky_share[3] = sky_side < 0.0 ? -1.0f : 1.0f;
    }
    if (tb_texels > 0) {
        const double inv_tb = 1.0 / static_cast<double>(tb_texels);
        for (int c = 0; c < 4; ++c) blob.terrain_blend[c] = static_cast<float>(tb_arg_sum[c] * inv_tb);
    }

    if (any_specular_workflow) {
        double dsum[3] = {}, asum[3] = {};
        std::uint64_t dn = 0, an = 0;
        for (std::size_t i = 0; i < total_texels; ++i) {
            if (!is_spec_texel[i] || blob.depth[i] == 0) continue;
            const float sr = raw_spec[i * 3], sg = raw_spec[i * 3 + 1], sb = raw_spec[i * 3 + 2];
            asum[0] += static_cast<double>(sr); asum[1] += static_cast<double>(sg); asum[2] += static_cast<double>(sb); ++an;
            if (std::max({sr, sg, sb}) <= 0.25f) { dsum[0] += static_cast<double>(sr); dsum[1] += static_cast<double>(sg); dsum[2] += static_cast<double>(sb); ++dn; }
        }
        const std::uint64_t use_n = dn > 0 ? dn : an;
        const double* use_sum = dn > 0 ? dsum : asum;
        if (use_n > 0) {
            for (int c = 0; c < 3; ++c) blob.specular_f0[c] = std::clamp(static_cast<float>(use_sum[c] / static_cast<double>(use_n)), 0.0f, 1.0f);
            const float base_r = std::max({blob.specular_f0[0], blob.specular_f0[1], blob.specular_f0[2]});
            for (std::size_t i = 0; i < total_texels; ++i) {
                if (!is_spec_texel[i] || blob.depth[i] == 0) continue;
                const float r = std::max({raw_spec[i * 3], raw_spec[i * 3 + 1], raw_spec[i * 3 + 2]});
                const float m_eff = r > base_r + 1e-3f ? std::clamp((r - base_r) / std::max(1.0f - base_r, 1e-4f), 0.0f, 1.0f) : 0.0f;
                full_surface[i * 4] = unorm8_clamped(m_eff);
            }
        }
    }

    // Derive half-size surface visibility and dilate albedo, normal+occlusion, emission and half-size surface (leaving depth undilated).
    (pace != nullptr ? *pace : ImpostorPace{}).run([&] { assets::impostor_finalize_atlases(blob, full_surface); });

    if (issues != nullptr) {
        if (any_pos_block) issues->push_back("impostor capture: Position block is not applied; the impostor captures the rest pose");
        if (any_scene_depth || (seen_capture_flags & 1u) != 0u) issues->push_back("impostor capture: Scene Depth reads its default (1.0) during capture");
        if (any_scene_color || (seen_capture_flags & 2u) != 0u) issues->push_back("impostor capture: Scene Color reads black during capture");
        if (any_globals) issues->push_back("impostor capture: Global properties read their defaults during capture");
    }

    out = std::move(blob);
    return true;
}

}  // namespace jage::renderer
