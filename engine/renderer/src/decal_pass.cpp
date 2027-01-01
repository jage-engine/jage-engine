// source: own, manual 15 "Decals"

// Decals, the GPU half.

#include <algorithm>
#include <cmath>
#include <cstring>
#include <tuple>

#include "jage/renderer/camera_depth.hpp"
#include "jage/core/diagnostics.hpp"
#include "jage/core/profiler.hpp"
#include "jage/platform/time.hpp"
#include "jage/renderer/decals.hpp"
#include "shader_internal.hpp"

namespace jage::renderer {
namespace r = rhi;
namespace rg = rendergraph;

namespace {
// decal meshes: position, normal, tangent, uv (vsDecalMesh's parameters)
constexpr r::VertexAttribute kDecalMeshAttributes[] = {
    {0, r::VertexFormat::Float3, 0, 0, "POSITION", 0}, {1, r::VertexFormat::Float3, 12, 0, "NORMAL", 0}, {2, r::VertexFormat::Float4, 24, 0, "TANGENT", 0}, {3, r::VertexFormat::Float2, 40, 0, "TEXCOORD", 0}};
// the decal buffers: albedo (sRGB colour), world normal (signed, half floats), metallic, occlusion, smoothness
constexpr r::Format kDBufferFormats[3] = {r::Format::RGBA8Srgb, r::Format::RGBA16Float, r::Format::RGBA8Unorm};
constexpr const char* kDBufferNames[3] = {"decal-dbuffer-albedo", "decal-dbuffer-normal", "decal-dbuffer-maos"};
// texture slots: the decal buffers are the layers of one half-float array, so a reader spends one array unit on them
bool layered_dbuffer(const r::Device& dev) { return dev.capabilities().binding == r::BindingModel::TextureSlots; }
r::Format dbuffer_format(std::uint32_t i, bool layered) { return layered ? r::Format::RGBA16Float : kDBufferFormats[i]; }
enum class Kind : std::uint8_t { DBuffer, DBufferMesh, Emissive, EmissiveMesh, ScreenSpace, ScreenSpaceMesh };
std::uint32_t dbuffer_targets(const DecalSettings& s) { return s.surface_data == DecalSettings::SurfaceData::Albedo ? 1u : s.surface_data == DecalSettings::SurfaceData::AlbedoNormal ? 2u : 3u; }
void rows(const Mat4& m, float* out) { for (int row = 0; row < 3; ++row) for (int col = 0; col < 4; ++col) out[row * 4 + col] = m.at(row, col); }
}  // namespace

namespace {
constexpr const char* kDecalDBuffer[3] = {"fsDBufferAlbedo", "fsDBufferAlbedoNormal", "fsDBufferAll"};
constexpr const char* kDecalDBufferMesh[3] = {"fsDBufferMeshAlbedo", "fsDBufferMeshAlbedoNormal", "fsDBufferMeshAll"};
}  // namespace

void Renderer::collect_decal_init_shaders(std::vector<shaders::CompileRequest>& out) const {
    const std::source_location where = std::source_location::current();
    auto add = [&](const char* entry, r::ShaderStage st) { out.push_back(shader_request(device_, "decal.slang", entry, st, {}, {}, where)); };
    add("vsDecal", r::ShaderStage::Vertex);
    add("vsDecalMesh", r::ShaderStage::Vertex);
    for (int i = 0; i < 3; ++i) { add(kDecalDBuffer[i], r::ShaderStage::Fragment); add(kDecalDBufferMesh[i], r::ShaderStage::Fragment); }
    add("fsEmissive", r::ShaderStage::Fragment);
    add("fsEmissiveMesh", r::ShaderStage::Fragment);
}

bool Renderer::init_decals(std::string& error) {
    JAGE_PROFILE_ZONE("renderer.init-decals", "renderer");
    decal_gpu_ = std::make_unique<DecalGpu>();
    DecalGpu& g = *decal_gpu_;
    auto stage = [&](std::unique_ptr<Shader>& s, const char* entry, r::ShaderStage st) { s = std::make_unique<Shader>(); return build_shader(device_, "decal.slang", entry, st, *s, error); };
    if (!stage(g.vs, "vsDecal", r::ShaderStage::Vertex) || !stage(g.vs_mesh, "vsDecalMesh", r::ShaderStage::Vertex)) return false;
    for (int i = 0; i < 3; ++i) if (!stage(g.fs_dbuffer[i], kDecalDBuffer[i], r::ShaderStage::Fragment) || !stage(g.fs_dbuffer_mesh[i], kDecalDBufferMesh[i], r::ShaderStage::Fragment)) return false;
    return stage(g.fs_emissive, "fsEmissive", r::ShaderStage::Fragment) && stage(g.fs_emissive_mesh, "fsEmissiveMesh", r::ShaderStage::Fragment);  // fsScreenSpace<V>: on first use
}

void Renderer::destroy_decals() {
    if (decal_gpu_ == nullptr) return;
    for (auto& [k, p] : decal_gpu_->pipelines) if (p.valid()) device_.destroy(p);
    for (const r::TextureHandle t : decal_gpu_->dbuffer) if (t.valid()) device_.destroy(t);
    decal_gpu_.reset();
}

void Renderer::rest_decals() noexcept {
    if (decal_gpu_ == nullptr) return;
    for (r::TextureHandle& t : decal_gpu_->dbuffer) if (t.valid()) { device_.destroy(t); t = {}; }
    decal_gpu_->width = decal_gpu_->height = 0;
    decal_gpu_->layers = 0;
}

void Renderer::reset_decal_frame() {
    decal_reads_.clear();
    if (decal_gpu_ == nullptr) return;
    DecalGpu& g = *decal_gpu_;
    // Decal buffers are released after kDecalBufferIdleFrames frames without DBuffer decals; a capture is no frame.
    if (!capturing_ && !secondary_) {
        if (g.wrote_dbuffer) g.idle_frames = 0;
        else if (g.idle_frames < kDecalBufferIdleFrames && ++g.idle_frames == kDecalBufferIdleFrames) {
            rest_decals();
        }
        g.wrote_dbuffer = false;
    }
    g.active = false; g.emissive = false; g.targets = 0; g.depth = false;
    g.records.clear();
    g.draws.clear();
    g.queued_active = false;
    g.queued_items.clear();
    g.queued_records.clear();
    g.queued_draws.clear();
}

void Renderer::decal_camera_indices(std::uint32_t out[3]) const noexcept {
    for (int i = 0; i < 3; ++i) out[i] = kNoDecalBuffer;
    if (decal_gpu_ == nullptr || capturing_ || !decal_gpu_->active || decal_gpu_->technique != DecalTechnique::DBuffer) return;
    const bool layered = layered_dbuffer(device_);
    for (std::uint32_t i = 0; i < decal_gpu_->targets; ++i) out[i] = device_.bindless_index(decal_gpu_->dbuffer[layered ? 0 : i]);
}

std::uint32_t Renderer::decal_buffer_count() const noexcept {
    std::uint32_t n = 0;
    if (decal_gpu_ != nullptr) for (const r::TextureHandle t : decal_gpu_->dbuffer) if (t.valid()) ++n;
    if (decal_gpu_ != nullptr && n != 0 && layered_dbuffer(device_)) n = decal_gpu_->layers;  // the array's layers
    return n;
}

bool Renderer::queued_decals_frame() const noexcept { return decal_gpu_ != nullptr && decal_gpu_->queued_active; }
bool Renderer::decal_screen_space_frame() const noexcept { return decal_gpu_ != nullptr && !capturing_ && decal_gpu_->active && decal_gpu_->technique == DecalTechnique::ScreenSpace; }

bool Renderer::decal_emissive_pass() const noexcept { return decal_gpu_ != nullptr && !capturing_ && decal_gpu_->active && decal_gpu_->technique == DecalTechnique::DBuffer && decal_gpu_->emissive; }

void Renderer::drain_decal_pending() {
    if (decal_gpu_ == nullptr) return;
    for (auto& [k, job] : decal_gpu_->pending) {
        if (r::PipelineHandle made; finish_pending_job(job, made)) decal_gpu_->pipelines[k] = made;
        else decal_gpu_->pipelines.erase(k);
    }
    decal_gpu_->pending.clear();
}

void Renderer::clear_decal_pipelines() {
    if (decal_gpu_ == nullptr) return;
    decal_gpu_->pending.clear();
    for (const auto& [k, h] : decal_gpu_->pipelines) if (h.valid()) device_.destroy(h);
    decal_gpu_->pipelines.clear();
}

namespace {
// The pipeline of a decal pass; `depth`: whether the pass has a depth buffer (the emissive passes always do).
r::GraphicsPipelineDesc decal_pipeline_desc(CameraDepth order, const Renderer::Shader& vs, const Renderer::Shader& fs, Kind kind, int targets, bool back_faces, std::uint32_t samples, bool depth, r::Format scene_depth_format, bool ldr, bool layered) {
    r::GraphicsPipelineDesc pd;
    pd.vertex = vs.object.get();
    pd.fragment = fs.object.get();
    const bool mesh = kind == Kind::DBufferMesh || kind == Kind::EmissiveMesh || kind == Kind::ScreenSpaceMesh;
    const bool screen_space = kind == Kind::ScreenSpace || kind == Kind::ScreenSpaceMesh;
    static const r::VertexBufferLayout layouts[] = {{sizeof(GpuVertex), false}};
    if (mesh) { pd.attributes = kDecalMeshAttributes; pd.vertex_buffers = layouts; }
    // the box: the faces facing away from the camera when it is inside the box, else those facing it (one fragment per pixel)
    pd.raster.cull = mesh ? r::CullMode::Back : back_faces ? r::CullMode::Front : r::CullMode::Back;
    if (kind == Kind::DBuffer || kind == Kind::DBufferMesh) {
        // the premultiplied sum in rgb, the product of one minus the alphas in alpha
        pd.color_count = static_cast<std::uint32_t>(targets);
        for (int i = 0; i < targets; ++i) {
            pd.color_formats[i] = dbuffer_format(static_cast<std::uint32_t>(i), layered);
            pd.blend[i].enabled = true;
            pd.blend[i].src_color = r::BlendFactor::One; pd.blend[i].dst_color = r::BlendFactor::OneMinusSrcAlpha;
            pd.blend[i].src_alpha = r::BlendFactor::Zero; pd.blend[i].dst_alpha = r::BlendFactor::OneMinusSrcAlpha;
        }
        pd.samples = 1;
    } else {
        pd.color_count = 1;
        pd.color_formats[0] = ldr ? r::Format::RGBA8Srgb : r::Format::RGBA16Float;
        pd.blend[0].enabled = true;
        pd.blend[0].src_color = r::BlendFactor::One;
        pd.blend[0].dst_color = screen_space ? r::BlendFactor::OneMinusSrcAlpha : r::BlendFactor::One;
        pd.blend[0].src_alpha = r::BlendFactor::Zero; pd.blend[0].dst_alpha = r::BlendFactor::One;  // the camera colour keeps its alpha
        pd.samples = samples;
    }
    // decal meshes test against the scene's depth (the prepass's, or the forward pass's for their emission); boxes do not test
    if (kind == Kind::Emissive || kind == Kind::EmissiveMesh || ((kind == Kind::DBuffer || kind == Kind::DBufferMesh || screen_space) && depth)) {
        pd.depth_format = (kind == Kind::DBuffer || kind == Kind::DBufferMesh) ? r::Format::D32Float : scene_depth_format;
        pd.depth.test = mesh;
        pd.depth.write = false;
        pd.depth.compare = order.nearer_equal();
    }
    pd.name = screen_space ? "renderer-decal-screen-space" : kind == Kind::Emissive || kind == Kind::EmissiveMesh ? "renderer-decal-emissive" : "renderer-decal-dbuffer";
    return pd;
}

template <class DecalState, class Take, class Make>
void ensure_decal_pipeline_with(r::Device& dev, DecalState& g, Kind kind, int targets, bool back, std::uint32_t samples, bool depth, r::Format scene_depth_format, bool ldr, Take&& take, Make&& make) {
    const int slot = targets + (depth && kind != Kind::Emissive && kind != Kind::EmissiveMesh ? 16 : 0) + (ldr && kind != Kind::DBuffer && kind != Kind::DBufferMesh ? 32 : 0);
    const auto key = std::make_tuple(static_cast<int>(kind), slot, back ? 1 : 0, static_cast<int>(samples));
    if (const auto it = g.pipelines.find(key); it != g.pipelines.end()) {
        if (!it->second.valid()) take(key, it->second);
        return;
    }
    if (ldr && (kind == Kind::Emissive || kind == Kind::EmissiveMesh)) {
        auto& dst = kind == Kind::EmissiveMesh ? g.fs_emissive_mesh_ldr : g.fs_emissive_ldr;
        if (dst == nullptr) {
            dst = std::make_unique<Renderer::Shader>();
            std::string error;
            if (!build_shader(dev, "decal.slang", kind == Kind::EmissiveMesh ? "fsEmissiveMesh" : "fsEmissive", r::ShaderStage::Fragment, {"JAGE_SCENE_LDR=1"}, *dst, error)) {
                core::emit(core::Severity::Error, "renderer", "decals: " + error);
                dst.reset();
                return;
            }
        }
    }
    const Renderer::Shader* vs = kind == Kind::DBufferMesh || kind == Kind::EmissiveMesh || kind == Kind::ScreenSpaceMesh ? g.vs_mesh.get() : g.vs.get();
    const Renderer::Shader* fs = kind == Kind::DBuffer ? g.fs_dbuffer[targets - 1].get() : kind == Kind::DBufferMesh ? g.fs_dbuffer_mesh[targets - 1].get()
                     : kind == Kind::Emissive ? (ldr ? g.fs_emissive_ldr.get() : g.fs_emissive.get())
                     : kind == Kind::EmissiveMesh ? (ldr ? g.fs_emissive_mesh_ldr.get() : g.fs_emissive_mesh.get())
                     : kind == Kind::ScreenSpaceMesh ? g.fs_screen_space_mesh[static_cast<std::uint32_t>(targets)].get() : g.fs_screen_space[static_cast<std::uint32_t>(targets)].get();
    if (vs == nullptr || fs == nullptr) return;
    const r::GraphicsPipelineDesc pd = decal_pipeline_desc(camera_depth(dev), *vs, *fs, kind, targets, back, samples, depth, scene_depth_format, ldr, layered_dbuffer(dev));
    g.pipelines[key] = make(key, pd);
}

template <class DecalState>
void ensure_decal_pipeline(r::Device& dev, DecalState& g, Kind kind, int targets, bool back, std::uint32_t samples, bool depth, r::Format scene_depth_format, bool ldr) {
    ensure_decal_pipeline_with(dev, g, kind, targets, back, samples, depth, scene_depth_format, ldr,
        [](const auto&, r::PipelineHandle&) {},
        [&](const auto&, const r::GraphicsPipelineDesc& pd) { return dev.create_graphics_pipeline(pd); });
}

// Flags of a Screen Space stage's key above its entry's variant
constexpr std::uint32_t kScreenSpaceLdr = 0x10000u, kScreenSpacePackedShadow = 0x20000u, kScreenSpaceBounce = 0x40000u;
std::string screen_space_entry(bool mesh, std::uint32_t key) { return std::string(mesh ? "fsScreenSpaceMesh<" : "fsScreenSpace<") + std::to_string(key & kDecalEntryBits) + ">"; }
std::vector<std::string> screen_space_defines(std::uint32_t key) {
    std::vector<std::string> defs;
    if ((key & kScreenSpaceLdr) != 0) defs.emplace_back("JAGE_SCENE_LDR=1");
    if ((key & kScreenSpacePackedShadow) != 0) defs.emplace_back("JAGE_SHADOW_PACKED=1");
    if ((key & kScreenSpaceBounce) != 0) defs.emplace_back("JAGE_GI_BOUNCE=1");
    if ((key & kDecalStraightEdges) != 0) defs.emplace_back("JAGE_STRAIGHT_EDGES=1");
    return defs;
}

std::string with_options(std::uint32_t key) {
    const bool straight = (key & kDecalStraightEdges) != 0u, bounce = (key & kScreenSpaceBounce) != 0u;
    return straight && bounce ? " with straight shadow edges and gi.bounce" : straight ? " with straight shadow edges" : bounce ? " with gi.bounce" : "";
}

template <class DecalState>
bool ensure_screen_space_shader(r::Device& dev, DecalState& g, bool mesh, std::uint32_t key) {
    auto& fs = (mesh ? g.fs_screen_space_mesh : g.fs_screen_space)[key];
    if (fs != nullptr) return true;
    const std::string name = screen_space_entry(mesh, key), lack_key = name + std::to_string(key);
    if (g.lacked.contains(lack_key)) return false;
    fs = std::make_unique<Renderer::Shader>();
    std::string error;
    if (build_shader(dev, "decal.slang", name, r::ShaderStage::Fragment, screen_space_defines(key), *fs, error)) return true;
    // a pack whose tiers have no gi.bounce or no straight shadow edges holds the forms without them, which prepare_decals then asks
    const bool plainer = (key & (kScreenSpaceBounce | kDecalStraightEdges)) != 0u;
    if (fs->result.missing) { g.lacked.insert(lack_key); core::emit(plainer ? core::Severity::Warning : core::Severity::Error, "renderer", "decals: " + name + with_options(key) + " is not in the game's shader pack: the decals " + (plainer ? "ask a form with fewer options" : "are left out")); }
    else core::emit(core::Severity::Error, "renderer", "decals: " + error);
    fs.reset();
    return false;
}
}  // namespace

void Renderer::ask_screen_space_decals(const RenderSettings& rs, bool meshes) {
    const std::uint32_t bits = decal_screen_space_variant(rs);
    const std::string variant = "<" + std::to_string(bits & kDecalEntryBits) + ">";
    for (const std::uint32_t form : {0u, 1u, 2u, 3u}) {
        const bool bounce = (form & 1u) != 0u, straight = (form & 2u) != 0u;
        if ((bounce && bounce_bit(rs) == 0u) || (straight && (bits & kDecalStraightEdges) == 0u)) continue;
        std::vector<std::string> defines;
        if (bounce) defines.emplace_back("JAGE_GI_BOUNCE=1");
        if (straight) defines.emplace_back("JAGE_STRAIGHT_EDGES=1");
        (void)ask_shader("decal.slang", "fsScreenSpace" + variant, r::ShaderStage::Fragment, defines);
        if (meshes) (void)ask_shader("decal.slang", "fsScreenSpaceMesh" + variant, r::ShaderStage::Fragment, defines);
    }
}

void Renderer::census_queued_decals() {
    if (census_settings_ == nullptr || !scene_hdr_active(*census_settings_)) return;
    ask_screen_space_decals(*census_settings_, false);
    flush_census_shaders();
    census_decals(DecalSettings{}, DecalTechnique::ScreenSpace, *census_settings_, false);
}

void Renderer::census_decals(const DecalSettings& settings, DecalTechnique technique, const RenderSettings& rs, bool meshes) {
    if (decal_gpu_ == nullptr) return;
    DecalGpu& g = *decal_gpu_;
    const bool ldr = !scene_hdr_active(rs);
    const bool shadow_packed = shadow_atlas_format() == r::Format::RGBA8Unorm;
    std::vector<std::uint8_t> samples(census_samples_.begin(), census_samples_.end());
    if (samples.empty()) samples.push_back(static_cast<std::uint8_t>(r::supported_samples(device_.capabilities(), rs.msaa)));
    if (technique == DecalTechnique::DBuffer) {
        if (!device_.supports_format(r::Format::RGBA16Float, r::TextureUsage::RenderTarget | r::TextureUsage::Sampled)) return;
        const int targets = settings.surface_data == DecalSettings::SurfaceData::Albedo ? 1 : settings.surface_data == DecalSettings::SurfaceData::AlbedoNormal ? 2 : 3;
        for (const bool depth : {false, true}) for (const bool back : {false, true}) ensure_decal_pipeline(device_, g, Kind::DBuffer, targets, back, 1, depth, scene_depth_format(), false);
        ensure_decal_pipeline(device_, g, Kind::DBufferMesh, targets, false, 1, true, scene_depth_format(), false);
        for (const std::uint8_t s : samples) {
            for (const bool back : {false, true}) ensure_decal_pipeline(device_, g, Kind::Emissive, 0, back, s, true, scene_depth_format(), ldr);
            ensure_decal_pipeline(device_, g, Kind::EmissiveMesh, 0, false, s, true, scene_depth_format(), ldr);
        }
    } else if (!ldr) {
        const std::uint32_t variant = decal_screen_space_variant(rs), options = (variant & kDecalStraightEdges) | (bounce_bit(rs) != 0u ? kScreenSpaceBounce : 0u);
        for (const std::uint32_t option : {0u, kDecalStraightEdges, kScreenSpaceBounce, kDecalStraightEdges | kScreenSpaceBounce}) {
            if ((option & ~options) != 0u) continue;
            const std::uint32_t skey = (variant & ~static_cast<std::uint32_t>(kDecalStraightEdges)) | (shadow_packed ? kScreenSpacePackedShadow : 0u) | option;
            const bool box_ok = ensure_screen_space_shader(device_, g, false, skey);
            const bool mesh_ok = meshes && ensure_screen_space_shader(device_, g, true, skey);
            for (const std::uint8_t s : samples) {
                // beside no decal mesh the boxes draw without the depth
                if (box_ok) for (const bool depth : {false, true}) for (const bool back : {false, true}) if (!depth || meshes) ensure_decal_pipeline(device_, g, Kind::ScreenSpace, static_cast<int>(skey), back, s, depth, scene_depth_format(), false);
                if (mesh_ok) ensure_decal_pipeline(device_, g, Kind::ScreenSpaceMesh, static_cast<int>(skey), false, s, true, scene_depth_format(), false);
            }
        }
    }
}

bool Renderer::make_decal_pipeline(int kind, int targets, bool back, std::uint32_t samples, bool depth, bool ldr) {
    DecalGpu& g = *decal_gpu_;
    const bool warming = warming_;
    warming_ = true;
    bool made = true;
    ensure_decal_pipeline_with(device_, g, static_cast<Kind>(kind), targets, back, samples, depth, scene_depth_format(), ldr,
        [&](const auto& key, r::PipelineHandle& out) {
            const auto p = g.pending.find(key);
            if (p == g.pending.end()) return;
            if (take_made(p->second, out)) g.pending.erase(p);
            else made = false;
        },
        [&](const auto& key, const r::GraphicsPipelineDesc& pd) {
            const r::PipelineHandle h = make_pipeline(pd, pd.name, g.pending[key]);
            if (g.pending[key] == nullptr) g.pending.erase(key);
            else made = false;
            return h;
        });
    warming_ = warming;
    return made;
}

// The opaques that read the decal buffers in their own entries: Lit's specialised variants and Terrain Lit.
bool Renderer::takes_decal_buffers(std::uint32_t program, std::uint32_t variant, bool transparent) noexcept {
    return !transparent && (((program == kLitProgram || program == kGroundSplatProgram) && (variant & kLitSpecialised) != 0) || program == kTerrainLitProgram);
}

// Automatic goes by the forms of the settings, a technique the project names stays. Without decals in the picture no surface reads the buffers.
DecalTechnique Renderer::next_decal_technique(const RenderSettings& next) const noexcept {
    return decal_gpu_ != nullptr && decal_gpu_->active ? decal_technique(decal_gpu_->settings, low_forms(next)) : DecalTechnique::ScreenSpace;
}

bool Renderer::decals_read_depth(const RenderSettings& s) const noexcept {
    return decal_gpu_ != nullptr && !capturing_ && decal_gpu_->active && scene_hdr_active(s) && next_decal_technique(s) == DecalTechnique::ScreenSpace;
}

bool Renderer::decals_emit() const noexcept {
    return std::ranges::any_of(decal_gpu_->draws, [&](const DecalGpu::Draw& d) { const GpuDecalMaterial* m = decal_materials_->record(d.material); return m != nullptr && (m->flags & kDecalEmission) != 0; });
}

bool Renderer::decals_between(const RenderSettings& s) const noexcept {
    return decals_read_depth(s) || (decal_gpu_ != nullptr && !capturing_ && decal_gpu_->active && next_decal_technique(s) == DecalTechnique::DBuffer && decals_emit());
}

std::uint32_t Renderer::ask_decal_pipelines(const RenderSettings& next, std::uint32_t samples) {
    if (decal_gpu_ == nullptr || (!decal_gpu_->active && !decal_gpu_->queued_active)) return 0;
    DecalGpu& g = *decal_gpu_;
    const bool ldr = !scene_hdr_active(next);
    std::uint32_t missing = 0;
    const std::uint32_t screen_space = decal_screen_space_variant(next) | (shadow_atlas_format() == r::Format::RGBA8Unorm ? kScreenSpacePackedShadow : 0u) | (bounce_bit(next) != 0u ? kScreenSpaceBounce : 0u);
    if (g.queued_active && !ldr && ensure_screen_space_shader(device_, g, false, screen_space))
        for (const DecalGpu::Draw& d : g.queued_draws) missing += make_decal_pipeline(static_cast<int>(Kind::ScreenSpace), static_cast<int>(screen_space), d.inside, samples, false, false) ? 0u : 1u;
    if (!g.active) return missing;
    if (next_decal_technique(next) == DecalTechnique::DBuffer) {
        const bool emissive = decals_emit();
        for (const DecalGpu::Draw& d : g.draws) {
            missing += make_decal_pipeline(static_cast<int>(d.mesh ? Kind::DBufferMesh : Kind::DBuffer), static_cast<int>(dbuffer_targets(g.settings)), d.inside, 1, g.depth, ldr) ? 0u : 1u;
            if (emissive) missing += make_decal_pipeline(static_cast<int>(d.mesh ? Kind::EmissiveMesh : Kind::Emissive), 0, d.inside, samples, true, ldr) ? 0u : 1u;
        }
        return missing;
    }
    if (ldr) return missing;
    for (const DecalGpu::Draw& d : g.draws) {
        if (!ensure_screen_space_shader(device_, g, d.mesh, screen_space)) continue;
        missing += make_decal_pipeline(static_cast<int>(d.mesh ? Kind::ScreenSpaceMesh : Kind::ScreenSpace), static_cast<int>(screen_space), d.inside, samples, g.depth, false) ? 0u : 1u;
    }
    return missing;
}

void Renderer::prepare_decals(const DecalSettings& settings, DecalTechnique technique, const RenderSettings& rs) {
    if (decal_gpu_ == nullptr) return;
    const bool ldr = !scene_hdr_active(rs);
    if (technique == DecalTechnique::DBuffer && !device_.supports_format(r::Format::RGBA16Float, r::TextureUsage::RenderTarget | r::TextureUsage::Sampled)) return;
    if (technique == DecalTechnique::ScreenSpace && ldr) return;
    JAGE_PROFILE_ZONE("decals-prepare", "renderer");
    DecalGpu& g = *decal_gpu_;
    g.ldr = ldr;
    g.settings = settings;
    g.technique = technique;
    g.samples = forward_samples(rs, camera_.camera);
    const Mat4 vp = frame_projection_ * frame_view_;
    const Frustum frustum = Frustum::from(vp);
    const schema::Vec3 eye = camera_.world.transform_point({0, 0, 0});
    // the near plane's reach from the eye: a box closer than it may cut the near plane
    const float aspect = static_cast<float>(unscaled_width(rs)) / static_cast<float>(std::max(1u, unscaled_height(rs)));
    const float near = camera_.camera.near_plane;
    const float half_h = camera_.camera.orthographic ? camera_.camera.ortho_size : near * std::tan(camera_.camera.fov * 3.14159265f / 360.0f);
    const float reach = std::sqrt(near * near + half_h * half_h * (1.0f + aspect * aspect));
    struct Item { GpuDecal record; std::uint32_t material = 0; bool mesh = false; std::uint32_t mesh_index = 0; bool inside = false; std::uint64_t entity = 0; };
    std::vector<Item> items;
    // Projectors need a bound material, a box in the frustum and some opacity left.
    for (const ExtractedDecal& d : extractor_.decals) {
        const auto mb = decal_material_binding_.find(d.projector.material.id);
        if (mb == decal_material_binding_.end()) continue;
        const GpuDecalMaterial* material = decal_materials_->record(mb->second);
        if (material == nullptr) continue;
        const DecalBox box = decal_box(d.projector, d.world);
        if (!frustum.contains_sphere(box.centre, box.radius)) continue;
        const float dx = box.centre.x - eye.x, dy = box.centre.y - eye.y, dz = box.centre.z - eye.z;
        const float distance = std::sqrt(dx * dx + dy * dy + dz * dz);
        const float fade = std::clamp(d.projector.opacity, 0.0f, 1.0f) * decal_distance_fade(distance, d.projector, settings.max_draw_distance);
        if (fade <= 0) continue;
        Item it;
        rows(box.box_to_world, it.record.box_to_world);
        rows(box.world_to_box, it.record.world_to_box);
        it.record.uv[0] = d.projector.uv_scale.x; it.record.uv[1] = d.projector.uv_scale.y; it.record.uv[2] = d.projector.uv_bias.x; it.record.uv[3] = d.projector.uv_bias.y;
        it.record.fade = fade;
        if ((material->flags & kDecalAngleFade) != 0u)
            it.record.angle = decal_angle_fade(d.projector.start_angle_fade, d.projector.end_angle_fade);
        it.record.layers = settings.decal_layers ? d.projector.rendering_layers : 0xFFFFFFFFu;
        it.material = mb->second;
        it.entity = d.entity;
        // the camera inside the box or the box within the near plane's reach of the eye: draw the far faces
        const schema::Vec3 local = box.world_to_box.transform_point(eye);
        const schema::Vec3 nearest = box.box_to_world.transform_point({std::clamp(local.x, -0.5f, 0.5f), std::clamp(local.y, -0.5f, 0.5f), std::clamp(local.z, -0.5f, 0.5f)});
        const float nx = nearest.x - eye.x, ny = nearest.y - eye.y, nz = nearest.z - eye.z;
        it.inside = std::sqrt(nx * nx + ny * ny + nz * nz) <= reach * 1.01f;
        items.push_back(it);
    }
    // Decal meshes in both techniques.
    std::uint32_t meshes = 0;
    for (const ExtractedInstance& e : extracted_) {
        if (!is_decal_mesh(e) || (e.layers & camera_.camera.layers) == 0) continue;
        const auto mb = mesh_binding_.find(e.mesh_key);
        const GpuMesh* mesh = mb != mesh_binding_.end() ? meshes_->mesh(mb->second) : nullptr;
        const auto dm = decal_material_binding_.find(e.material_key);
        const std::uint32_t material = dm != decal_material_binding_.end() ? dm->second : 0xFFFFFFFFu;
        if (mesh == nullptr || mesh->lods.empty() || decal_materials_->record(material) == nullptr) continue;
        if (mesh->layout != 0) {
            // the decal passes read JAGE's vertex
            if ((indirect_warned_ & 16u) == 0) core::emit(core::Severity::Error, "renderer", "a decal mesh with a packed vertex stream draws nothing; give it float attributes");
            indirect_warned_ |= 16u;
            continue;
        }
        const schema::Vec3 c = e.world.transform_point(mesh->bounds_center);
        if (rs.frustum_culling && !frustum.contains_sphere(c, mesh->bounds_radius * max_scale(e.world))) continue;
        Item it;
        it.mesh = true;
        it.mesh_index = mb->second;
        it.material = material;
        it.entity = e.entity.id();
        rows(e.world, it.record.box_to_world);
        rows(e.world.inverse(), it.record.world_to_box);
        it.record.uv[0] = 1; it.record.uv[1] = 1; it.record.uv[2] = 0; it.record.uv[3] = 0;
        items.push_back(it);
        ++meshes;
    }
    if (items.empty()) return;
    // Break ties in material priority by material key and entity.
    std::vector<DecalSortKey> keys;
    keys.reserve(items.size());
    for (const Item& it : items) keys.push_back(DecalSortKey{decal_materials_->record(it.material)->draw_order, decal_materials_->key(it.material), it.entity});
    const std::vector<std::uint32_t> order = decal_draw_order(keys);
    // instanced draws: consecutive decals of one material, form and face choice
    for (const std::uint32_t k : order) {
        const Item& it = items[k];
        if (g.draws.empty() || g.draws.back().mesh != it.mesh || g.draws.back().material != it.material || g.draws.back().inside != it.inside || g.draws.back().mesh_index != it.mesh_index) {
            DecalGpu::Draw d;
            d.mesh = it.mesh; d.material = it.material; d.mesh_index = it.mesh_index; d.inside = it.inside;
            d.first = static_cast<std::uint32_t>(g.records.size());
            g.draws.push_back(d);
        }
        g.records.push_back(it.record);
        ++g.draws.back().count;
        if ((decal_materials_->record(it.material)->flags & kDecalEmission) != 0) g.emissive = true;
    }
    if (technique == DecalTechnique::ScreenSpace) g.emissive = false;  // the screen space pass adds the emission itself
    g.active = true;
    stats_.decals = static_cast<std::uint32_t>(items.size()) - meshes;
    stats_.decal_meshes = meshes;
    g.instances = frame_buffer(std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t*>(g.records.data()), g.records.size() * sizeof(GpuDecal)), r::BufferUsage::Storage, "decals");
    (void)decal_materials_->constant_buffer();  // uploaded before recording: the passes bind it from job threads
    // every pipeline the passes bind exists before recording
    const auto ensure = [&](Kind kind, int targets, bool back, std::uint32_t samples, bool depth) { (void)make_decal_pipeline(static_cast<int>(kind), targets, back, samples, depth, g.ldr); };
    if (technique == DecalTechnique::DBuffer) {
        g.targets = dbuffer_targets(settings);
        // the decal buffers: persistent, recreated with the camera's size or count
        const bool layered = layered_dbuffer(device_);
        for (std::uint32_t i = 0; i < 3; ++i) {
            const bool want = layered ? i == 0 : i < g.targets;
            if (g.dbuffer[i].valid() && (!want || g.width != rs.width || g.height != rs.height || (layered && g.layers != g.targets))) { device_.destroy(g.dbuffer[i]); g.dbuffer[i] = {}; }
            if (want && !g.dbuffer[i].valid()) {
                r::TextureDesc td;
                td.width = rs.width; td.height = rs.height;
                td.format = dbuffer_format(i, layered);
                td.usage = r::TextureUsage::RenderTarget | r::TextureUsage::Sampled | r::TextureUsage::Bindless;
                td.name = layered ? "decal-dbuffer-layers" : kDBufferNames[i];
                if (layered) { td.type = r::TextureType::Texture2DArray; td.layers = g.targets; }
                g.dbuffer[i] = device_.create_texture(td);
                g.dbuffer_state[i] = r::ResourceState::Common;
            }
        }
        g.layers = layered ? g.targets : 0;
        g.width = rs.width; g.height = rs.height;
        g.wrote_dbuffer = true;
        g.depth = meshes > 0;  // the prepass keeps its depth buffer for them (DecalFeature::requires_prepass_depth)
        for (const DecalGpu::Draw& d : g.draws) {
            ensure(d.mesh ? Kind::DBufferMesh : Kind::DBuffer, static_cast<int>(g.targets), d.inside, 1, g.depth);
            if (g.emissive) ensure(d.mesh ? Kind::EmissiveMesh : Kind::Emissive, 0, d.inside, g.samples, true);
        }
        for (Bucket& b : buckets_) if (takes_decal_buffers(b.program, b.variant, b.transparent)) b.variant |= kLitDBuffer;
        stats_.dbuffer = true;
    } else {
        // the Screen Space entry's variant: the shadow kernel radius fixed where the frame's is 0 or 1, the probe blending
        const bool shadow_packed = shadow_atlas_format() == r::Format::RGBA8Unorm;
        const std::uint32_t variant = decal_screen_space_variant(rs);
        const std::uint32_t want = variant | (g.ldr ? kScreenSpaceLdr : 0u) | (shadow_packed ? kScreenSpacePackedShadow : 0u) | (bounce_bit(rs) != 0u ? kScreenSpaceBounce : 0u);
        const std::uint32_t former = want ^ kScreenSpaceBounce;
        g.depth = meshes > 0;  // decal meshes test against the forward depth
        const bool boxes = items.size() > meshes;
        const auto has = [&](bool mesh, std::uint32_t key) {
            const auto& shaders = mesh ? g.fs_screen_space_mesh : g.fs_screen_space;
            const auto it = shaders.find(key);
            return it != shaders.end() && it->second != nullptr;
        };
        const auto pipelines_ready = [&](std::uint32_t key) {
            bool ready = true;
            for (const DecalGpu::Draw& d : g.draws) {
                const Kind kind = d.mesh ? Kind::ScreenSpaceMesh : Kind::ScreenSpace;
                ensure(kind, static_cast<int>(key), d.inside, g.samples, g.depth);
                const auto it = g.pipelines.find(std::make_tuple(static_cast<int>(kind), static_cast<int>(key) + (g.depth ? 16 : 0) + (g.ldr ? 32 : 0), d.inside ? 1 : 0, static_cast<int>(g.samples)));
                ready = ready && it != g.pipelines.end() && it->second.valid();
            }
            return ready;
        };
        const auto stages = [&](std::uint32_t key) { return (!boxes || ensure_screen_space_shader(device_, g, false, key)) && (meshes == 0 || ensure_screen_space_shader(device_, g, true, key)); };
        // gi.bounce turned: the decals keep the form they drew with until the worker has the other one
        if (pipeline_maker_ != nullptr && !capturing_ && g.screen_space_variant == former && (!boxes || has(false, former)) && (meshes == 0 || has(true, former))) {
            bool made = true;
            for (const bool mesh : {false, true}) {
                if ((mesh ? meshes == 0 : !boxes) || has(mesh, want)) continue;
                const std::string name = screen_space_entry(mesh, want), lack_key = name + std::to_string(want);
                std::string error;
                if (g.lacked.contains(lack_key) || !make_fragment(g.pending_screen_space[{mesh, want}], "decal.slang", name, screen_space_defines(want), (mesh ? g.fs_screen_space_mesh : g.fs_screen_space)[want], error)) { made = false; continue; }
                if (error.empty()) continue;
                g.lacked.insert(lack_key);
                core::emit(core::Severity::Warning, "renderer", "decals: " + name + " did not follow gi.bounce: " + error);
                made = false;
            }
            if (!made || !pipelines_ready(want)) { (void)pipelines_ready(former); return; }
            g.screen_space_variant = want;
            return;
        }
        g.screen_space_variant = want;
        if (!stages(want)) {
            // what the pack lacks: without the straight edges, then without gi.bounce, then without both
            bool found = false;
            for (const std::uint32_t option : {kDecalStraightEdges, kScreenSpaceBounce, kDecalStraightEdges | kScreenSpaceBounce}) {
                if (found || (want & option) != option) continue;
                g.screen_space_variant = want & ~option;
                found = stages(g.screen_space_variant);
            }
            if (!found) { g.active = false; return; }
        }
        (void)pipelines_ready(g.screen_space_variant);
    }
}

void queued_decal_record(const QueuedDecal& d, const schema::Vec3& origin, GpuDecal& out) noexcept {
    const schema::Vec3 n = d.normal, t = d.tangent;
    const schema::Vec3 b{n.y * t.z - n.z * t.y, n.z * t.x - n.x * t.z, n.x * t.y - n.y * t.x};
    const schema::Vec3 p{d.position.x - origin.x, d.position.y - origin.y, d.position.z - origin.z};
    const float s = std::max(d.size, 1e-4f), z = std::max(d.depth, 1e-4f);
    const schema::Vec3 axes[3] = {t, b, n};
    const float scale[3] = {s, s, z};
    // box to world: the axes scaled in the columns; world to box: the axes over their scales in the rows
    for (int row = 0; row < 3; ++row) {
        const float pr = row == 0 ? p.x : row == 1 ? p.y : p.z;
        for (int col = 0; col < 3; ++col) {
            const schema::Vec3& a = axes[col];
            out.box_to_world[row * 4 + col] = (row == 0 ? a.x : row == 1 ? a.y : a.z) * scale[col];
        }
        out.box_to_world[row * 4 + 3] = pr;
        const schema::Vec3& a = axes[row];
        out.world_to_box[row * 4 + 0] = a.x / scale[row];
        out.world_to_box[row * 4 + 1] = a.y / scale[row];
        out.world_to_box[row * 4 + 2] = a.z / scale[row];
        out.world_to_box[row * 4 + 3] = -(a.x * p.x + a.y * p.y + a.z * p.z) / scale[row];
    }
    out.uv[0] = 1; out.uv[1] = 1; out.uv[2] = 0; out.uv[3] = 0;
    out.fade = d.opacity;
    out.angle = {};
    out.layers = 0xFFFFFFFFu;
}

void Renderer::prepare_queued_decals(const RenderSettings& rs) {
    if (decal_gpu_ == nullptr || queued_decals_.empty() || !scene_hdr_active(rs)) return;
    JAGE_PROFILE_ZONE("decals-queued-prepare", "renderer");
    const std::int64_t cpu_start = platform::thread_cpu_ns();
    DecalGpu& g = *decal_gpu_;
    g.samples = forward_samples(rs, camera_.camera);
    const Frustum frustum = Frustum::from(frame_projection_ * frame_view_);
    const schema::Vec3 eye = camera_.world.transform_point({0, 0, 0});
    const float aspect = static_cast<float>(unscaled_width(rs)) / static_cast<float>(std::max(1u, unscaled_height(rs)));
    const float near = camera_.camera.near_plane;
    const float half_h = camera_.camera.orthographic ? camera_.camera.ortho_size : near * std::tan(camera_.camera.fov * 3.14159265f / 360.0f);
    const float reach = std::sqrt(near * near + half_h * half_h * (1.0f + aspect * aspect));
    const schema::Vec3 origin = render_origin_;
    // culled as the projectors are: the box's sphere against the frustum, then the distance fade
    std::uint32_t index = 0;
    for (const QueuedDecal& d : queued_decals_) {
        const GpuDecalMaterial* m = decal_materials_->record(d.material);
        if (m == nullptr || d.opacity <= 0) continue;
        const schema::Vec3 c{d.position.x - origin.x, d.position.y - origin.y, d.position.z - origin.z};
        const float radius = 0.5f * std::sqrt(2 * d.size * d.size + d.depth * d.depth);
        if (!frustum.contains_sphere(c, radius)) continue;
        const float dx = c.x - eye.x, dy = c.y - eye.y, dz = c.z - eye.z;
        const float distance = std::sqrt(dx * dx + dy * dy + dz * dz);
        DecalProjector fade_rule;
        fade_rule.draw_distance = d.draw_distance;
        const float fade = d.opacity * decal_distance_fade(distance, fade_rule);
        if (fade <= 0) continue;
        DecalGpu::QueuedItem it;
        queued_decal_record(d, origin, it.record);
        it.record.fade = fade;
        it.material = d.material;
        it.order = m->draw_order;
        it.index = index++;
        it.inside = distance <= radius + reach * 1.01f;
        g.queued_items.push_back(it);
    }
    stats_.queued_decals = static_cast<std::uint32_t>(g.queued_items.size());
    if (g.queued_items.empty()) { stats_.queued_decal_cpu_ns = platform::thread_cpu_ns() - cpu_start; return; }
    // the material's draw order, then the material, the face choice and the queue's order: newer decals over older ones
    std::sort(g.queued_items.begin(), g.queued_items.end(), [](const DecalGpu::QueuedItem& a, const DecalGpu::QueuedItem& b) {
        return std::tie(a.order, a.material, a.inside, a.index) < std::tie(b.order, b.material, b.inside, b.index);
    });
    for (const DecalGpu::QueuedItem& it : g.queued_items) {
        if (g.queued_draws.empty() || g.queued_draws.back().material != it.material || g.queued_draws.back().inside != it.inside) {
            DecalGpu::Draw d;
            d.material = it.material; d.inside = it.inside;
            d.first = static_cast<std::uint32_t>(g.queued_records.size());
            g.queued_draws.push_back(d);
        }
        g.queued_records.push_back(it.record);
        ++g.queued_draws.back().count;
    }
    // the frame's form, or the fullest one the shader pack holds: without the straight edges, without gi.bounce, without both
    const std::uint32_t want = decal_screen_space_variant(rs) | (shadow_atlas_format() == r::Format::RGBA8Unorm ? kScreenSpacePackedShadow : 0u) | (bounce_bit(rs) != 0u ? kScreenSpaceBounce : 0u);
    bool found = false;
    for (const std::uint32_t option : {0u, kDecalStraightEdges, kScreenSpaceBounce, kDecalStraightEdges | kScreenSpaceBounce}) {
        if (found || (want & option) != option) continue;
        g.queued_variant = want & ~option;
        found = ensure_screen_space_shader(device_, g, false, g.queued_variant);
    }
    if (!found) { stats_.queued_decal_cpu_ns = platform::thread_cpu_ns() - cpu_start; return; }
    g.queued_instances = frame_buffer(std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t*>(g.queued_records.data()), g.queued_records.size() * sizeof(GpuDecal)), r::BufferUsage::Storage, "queued-decals");
    (void)decal_materials_->constant_buffer();
    for (const DecalGpu::Draw& d : g.queued_draws) (void)make_decal_pipeline(static_cast<int>(Kind::ScreenSpace), static_cast<int>(g.queued_variant), d.inside, g.samples, false, false);
    g.queued_active = true;
    stats_.queued_decal_cpu_ns = platform::thread_cpu_ns() - cpu_start;
}

namespace {
// binds what a decal stage declares by name
struct DecalBinder {
    r::BufferHandle camera, decals, materials, lights, clusters, shadows, probes, cluster_probes;
    r::BindingKind record_kind = r::BindingKind::StorageBuffer;
    void bind(r::CommandList& list, const Renderer::Shader& s, std::uint32_t material) const {
        for (const r::ShaderBinding& b : s.bindings) {
            if (b.name == "gCamera") list.set_parameter_buffer(r::BindingKind::ConstantBuffer, b.slot, camera, 0);
            else if (b.name == "gDecals") list.set_parameter_buffer(r::BindingKind::StorageBuffer, b.slot, decals, 0);
            else if (b.name == "gDecalMaterial") list.set_parameter_buffer(r::BindingKind::ConstantBuffer, b.slot, materials, static_cast<std::uint64_t>(DecalMaterialStore::gpu_index(material)) * DecalMaterialStore::kStride);
            else if (b.name == "gLights") list.set_parameter_buffer(record_kind, b.slot, lights, 0);
            else if (b.name == "gShadows") list.set_parameter_buffer(r::BindingKind::StorageBuffer, b.slot, shadows, 0);
            else if (b.name == "gClusterLights") list.set_parameter_buffer(r::BindingKind::StorageBuffer, b.slot, clusters, 0);
            else if (b.name == "gProbes") list.set_parameter_buffer(r::BindingKind::StorageBuffer, b.slot, probes, 0);
            else if (b.name == "gClusterProbes") list.set_parameter_buffer(r::BindingKind::StorageBuffer, b.slot, cluster_probes, 0);
        }
    }
};
}  // namespace

void Renderer::record_decals(FeatureFrame& frame) {
    if (decal_gpu_ == nullptr || !decal_gpu_->active) return;
    DecalGpu& g = *decal_gpu_;
    rg::Graph& graph = frame.graph;
    DecalBinder binder{camera_buffer_, g.instances, decal_materials_->constant_buffer(), light_buffer_, cluster_buffer_, shadow_buffer_, probe_buffer_, cluster_probe_buffer_, record_kind_};
    const std::uint32_t width = frame.width, height = frame.height;
    const bool layers = g.settings.decal_layers && frame.prepass_layers.valid();
    if (g.technique == DecalTechnique::DBuffer) {
        if (!frame.prepass_depth.valid() || !frame.normals.valid() || (g.depth && !frame.prepass_zbuffer.valid())) { core::emit(core::Severity::Error, "renderer", "decals: the DBuffer technique without the depth-normals prepass"); return; }
        rg::PassDesc p;
        forward_pass_names_.emplace_back("decal-dbuffer");
        p.name = forward_pass_names_.back();
        std::vector<rg::TextureId> targets;
        const bool layered = layered_dbuffer(device_);
        const rg::TextureId dbuffer_layers = layered ? graph.import_texture(g.dbuffer[0], g.dbuffer_state[0], "decal-dbuffer-layers") : rg::TextureId{};
        for (std::uint32_t i = 0; i < g.targets; ++i) {
            const rg::TextureId t = layered ? dbuffer_layers : graph.import_texture(g.dbuffer[i], g.dbuffer_state[i], kDBufferNames[i]);
            rg::PassAttachment a;
            a.texture = t;
            a.layer = layered ? i : 0u;
            a.load = r::LoadOp::Clear;
            a.store = r::StoreOp::Store;
            a.clear[0] = a.clear[1] = a.clear[2] = 0; a.clear[3] = 1;  // nothing yet: the surface keeps all of its value
            p.colors.push_back(a);
            targets.push_back(t);
        }
        if (g.depth) {
            p.depth.texture = frame.prepass_zbuffer;
            p.depth.load = r::LoadOp::Load;
            // the scene's own depth where the prepass filled it: the forward passes test against it after this pass
            p.depth.store = frame.prepass_zbuffer.index == frame.depth.index ? r::StoreOp::Store : r::StoreOp::DontCare;
        }
        p.reads = {rg::ResourceUse{frame.prepass_depth, rg::Access::ShaderRead}, rg::ResourceUse{frame.normals, rg::Access::ShaderRead}};
        if (layers) p.reads.push_back(rg::ResourceUse{frame.prepass_layers, rg::Access::ShaderRead});
        if (snow_frame() && overhead_id_.valid()) p.reads.push_back(rg::ResourceUse{overhead_id_, rg::Access::ShaderRead});
        const rg::TextureId depth_tex = frame.prepass_depth, normal_tex = frame.normals, layer_tex = layers ? frame.prepass_layers : rg::TextureId{};
        p.execute = [this, width, height, binder, depth_tex, normal_tex, layer_tex](rg::PassContext& ctx) {
            JAGE_PROFILE_ZONE("decal-dbuffer", "renderer");
            const DecalGpu& gg = *decal_gpu_;
            ctx.list.set_viewport(r::Viewport{0, 0, static_cast<float>(width), static_cast<float>(height), 0, 1});
            ctx.list.set_scissor(r::Rect{0, 0, width, height});
            const std::uint32_t push[8] = {0, device_.bindless_index(ctx.texture(depth_tex)), device_.bindless_index(ctx.texture(normal_tex)), layer_tex.valid() ? device_.bindless_index(ctx.texture(layer_tex)) : 0xFFFFFFFFu, 0, 0, 0, 0};
            BindlessWindowTracker windows(ctx.list, &window_switches_);
            for (const DecalGpu::Draw& d : gg.draws) {
                const auto it = gg.pipelines.find(std::make_tuple(static_cast<int>(d.mesh ? Kind::DBufferMesh : Kind::DBuffer), static_cast<int>(gg.targets) + (gg.depth ? 16 : 0), d.inside ? 1 : 0, 1));
                if (it == gg.pipelines.end() || !it->second.valid()) continue;
                windows.use(decal_materials_->window(d.material));
                ctx.list.set_pipeline(it->second);
                binder.bind(ctx.list, d.mesh ? *gg.vs_mesh : *gg.vs, d.material);
                binder.bind(ctx.list, d.mesh ? *gg.fs_dbuffer_mesh[gg.targets - 1] : *gg.fs_dbuffer[gg.targets - 1], d.material);
                bind_pass_textures(ctx.list, d.mesh ? *gg.fs_dbuffer_mesh[gg.targets - 1] : *gg.fs_dbuffer[gg.targets - 1]);
                std::uint32_t pc[8];
                std::memcpy(pc, push, sizeof pc);
                pc[0] = d.first;
                ctx.list.push_constants(std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t*>(pc), sizeof pc));
                if (d.mesh) {
                    const GpuLod& lod = meshes_->mesh(d.mesh_index)->lods[0];
                    ctx.list.set_vertex_buffer(0, lod.vertices, lod.vertex_offset);
                    ctx.list.set_index_buffer(lod.indices, lod.index_type, lod.index_offset);
                    ctx.list.draw_indexed(lod.index_count, d.count, 0, 0, 0);
                } else {
                    ctx.list.draw(36, d.count, 0, 0);
                }
            }
        };
        (void)graph.add_pass(std::move(p));
        for (std::uint32_t i = 0; i < (layered ? 1u : g.targets); ++i) { graph.export_resource(targets[i], r::ResourceState::ShaderRead); g.dbuffer_state[i] = r::ResourceState::ShaderRead; decal_reads_.push_back(targets[i]); }
        stats_.decal_draws += static_cast<std::uint32_t>(g.draws.size());
        return;
    }
    // Screen Space: blended onto the camera colour after the opaques, lit as its own surface
    rg::PassDesc p;
    forward_pass_names_.emplace_back("decal-screen-space");
    p.name = forward_pass_names_.back();
    rg::PassAttachment a;
    a.texture = frame.color;
    a.load = r::LoadOp::Load;
    a.store = r::StoreOp::Store;
    p.colors = {a};
    if (g.depth) {
        // decal meshes test against the forward depth
        p.depth.texture = frame.depth;
        p.depth.load = r::LoadOp::Load;
        p.depth.store = r::StoreOp::Store;
    }
    p.reads = scene_reads_;
    p.reads.push_back(rg::ResourceUse{frame.linear_depth, rg::Access::ShaderRead});
    if (layers) p.reads.push_back(rg::ResourceUse{frame.prepass_layers, rg::Access::ShaderRead});
    const rg::TextureId depth_tex = frame.linear_depth, layer_tex = layers ? frame.prepass_layers : rg::TextureId{};
    const std::uint32_t quality = static_cast<std::uint32_t>(g.settings.normal_blend);
    const std::uint32_t samples = frame.samples;
    // lit as a surface: a texture slots device binds the environment and the fog's sky view only when declared
    const std::vector<r::TextureHandle> slot_reads = camera_slot_reads({});
    p.execute = [this, width, height, binder, depth_tex, layer_tex, quality, samples, slot_reads](rg::PassContext& ctx) {
        JAGE_PROFILE_ZONE("decal-screen-space", "renderer");
        if (!slot_reads.empty()) ctx.list.use_resources(slot_reads, {});
        const DecalGpu& gg = *decal_gpu_;
        ctx.list.set_viewport(r::Viewport{0, 0, static_cast<float>(width), static_cast<float>(height), 0, 1});
        ctx.list.set_scissor(r::Rect{0, 0, width, height});
        const std::uint32_t push[8] = {0, device_.bindless_index(ctx.texture(depth_tex)), 0xFFFFFFFFu, layer_tex.valid() ? device_.bindless_index(ctx.texture(layer_tex)) : 0xFFFFFFFFu, quality, 0, 0, 0};
        BindlessWindowTracker windows(ctx.list, &window_switches_);
        for (const DecalGpu::Draw& d : gg.draws) {
            const auto it = gg.pipelines.find(std::make_tuple(static_cast<int>(d.mesh ? Kind::ScreenSpaceMesh : Kind::ScreenSpace), static_cast<int>(gg.screen_space_variant) + (gg.depth ? 16 : 0) + (gg.ldr ? 32 : 0), d.inside ? 1 : 0, static_cast<int>(samples)));
            if (it == gg.pipelines.end() || !it->second.valid()) continue;
            const auto& shaders = d.mesh ? gg.fs_screen_space_mesh : gg.fs_screen_space;
            const auto fs = shaders.find(gg.screen_space_variant);
            if (fs == shaders.end() || fs->second == nullptr) continue;
            windows.use(decal_materials_->window(d.material));
            ctx.list.set_pipeline(it->second);
            binder.bind(ctx.list, d.mesh ? *gg.vs_mesh : *gg.vs, d.material);
            binder.bind(ctx.list, *fs->second, d.material);
            bind_pass_textures(ctx.list, *fs->second);
            std::uint32_t pc[8];
            std::memcpy(pc, push, sizeof pc);
            pc[0] = d.first;
            ctx.list.push_constants(std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t*>(pc), sizeof pc));
            if (d.mesh) {
                const GpuLod& lod = meshes_->mesh(d.mesh_index)->lods[0];
                ctx.list.set_vertex_buffer(0, lod.vertices, lod.vertex_offset);
                ctx.list.set_index_buffer(lod.indices, lod.index_type, lod.index_offset);
                ctx.list.draw_indexed(lod.index_count, d.count, 0, 0, 0);
            } else {
                ctx.list.draw(36, d.count, 0, 0);
            }
        }
    };
    (void)graph.add_pass(std::move(p));
    stats_.decal_screen_space = true;
    stats_.decal_draws += static_cast<std::uint32_t>(g.draws.size());
}

void Renderer::record_queued_decals(FeatureFrame& frame) {
    if (decal_gpu_ == nullptr || !decal_gpu_->queued_active) return;
    DecalGpu& g = *decal_gpu_;
    DecalBinder binder{camera_buffer_, g.queued_instances, decal_materials_->constant_buffer(), light_buffer_, cluster_buffer_, shadow_buffer_, probe_buffer_, cluster_probe_buffer_, record_kind_};
    if (!frame.linear_depth.valid()) { core::emit(core::Severity::Error, "renderer", "queued decals: the frame has no linear depth"); return; }
    rg::PassDesc p;
    forward_pass_names_.emplace_back("decal-queued");
    p.name = forward_pass_names_.back();
    rg::PassAttachment a;
    a.texture = frame.color;
    a.load = r::LoadOp::Load;
    a.store = r::StoreOp::Store;
    p.colors = {a};
    p.reads = scene_reads_;
    p.reads.push_back(rg::ResourceUse{frame.linear_depth, rg::Access::ShaderRead});
    const rg::TextureId depth_tex = frame.linear_depth;
    const std::uint32_t width = frame.width, height = frame.height, samples = frame.samples;
    const std::vector<r::TextureHandle> slot_reads = camera_slot_reads({});
    p.execute = [this, width, height, binder, depth_tex, samples, slot_reads](rg::PassContext& ctx) {
        JAGE_PROFILE_ZONE("decal-queued", "renderer");
        if (!slot_reads.empty()) ctx.list.use_resources(slot_reads, {});
        const DecalGpu& gg = *decal_gpu_;
        ctx.list.set_viewport(r::Viewport{0, 0, static_cast<float>(width), static_cast<float>(height), 0, 1});
        ctx.list.set_scissor(r::Rect{0, 0, width, height});
        const std::uint32_t push[8] = {0, device_.bindless_index(ctx.texture(depth_tex)), 0xFFFFFFFFu, 0xFFFFFFFFu, static_cast<std::uint32_t>(DecalSettings::NormalBlend::Low), 0, 0, 0};
        const auto fs = gg.fs_screen_space.find(gg.queued_variant);
        if (fs == gg.fs_screen_space.end() || fs->second == nullptr) return;
        BindlessWindowTracker windows(ctx.list, &window_switches_);
        for (const DecalGpu::Draw& d : gg.queued_draws) {
            const auto it = gg.pipelines.find(std::make_tuple(static_cast<int>(Kind::ScreenSpace), static_cast<int>(gg.queued_variant), d.inside ? 1 : 0, static_cast<int>(samples)));
            if (it == gg.pipelines.end() || !it->second.valid()) continue;
            windows.use(decal_materials_->window(d.material));
            ctx.list.set_pipeline(it->second);
            binder.bind(ctx.list, *gg.vs, d.material);
            binder.bind(ctx.list, *fs->second, d.material);
            bind_pass_textures(ctx.list, *fs->second);
            std::uint32_t pc[8];
            std::memcpy(pc, push, sizeof pc);
            pc[0] = d.first;
            ctx.list.push_constants(std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t*>(pc), sizeof pc));
            ctx.list.draw(36, d.count, 0, 0);
        }
    };
    (void)frame.graph.add_pass(std::move(p));
    stats_.decal_draws += static_cast<std::uint32_t>(g.queued_draws.size());
}

void Renderer::add_decal_emissive_pass(FeatureFrame& frame) {
    DecalGpu& g = *decal_gpu_;
    rg::Graph& graph = frame.graph;
    DecalBinder binder{camera_buffer_, g.instances, decal_materials_->constant_buffer(), light_buffer_, cluster_buffer_, shadow_buffer_, probe_buffer_, cluster_probe_buffer_, record_kind_};
    const bool layers = g.settings.decal_layers && frame.prepass_layers.valid();
    rg::PassDesc p;
    forward_pass_names_.emplace_back("decal-emissive");
    p.name = forward_pass_names_.back();
    rg::PassAttachment a;
    a.texture = frame.color;
    a.load = r::LoadOp::Load;
    a.store = r::StoreOp::Store;
    p.colors = {a};
    p.depth.texture = frame.depth;
    p.depth.load = r::LoadOp::Load;
    p.depth.store = r::StoreOp::Store;
    p.reads = {rg::ResourceUse{frame.prepass_depth, rg::Access::ShaderRead}, rg::ResourceUse{frame.normals, rg::Access::ShaderRead}};
    if (layers) p.reads.push_back(rg::ResourceUse{frame.prepass_layers, rg::Access::ShaderRead});
    const rg::TextureId depth_tex = frame.prepass_depth, normal_tex = frame.normals, layer_tex = layers ? frame.prepass_layers : rg::TextureId{};
    const std::uint32_t width = frame.width, height = frame.height, samples = frame.samples;
    p.execute = [this, width, height, binder, depth_tex, normal_tex, layer_tex, samples](rg::PassContext& ctx) {
        JAGE_PROFILE_ZONE("decal-emissive", "renderer");
        const DecalGpu& gg = *decal_gpu_;
        ctx.list.set_viewport(r::Viewport{0, 0, static_cast<float>(width), static_cast<float>(height), 0, 1});
        ctx.list.set_scissor(r::Rect{0, 0, width, height});
        const std::uint32_t push[8] = {0, device_.bindless_index(ctx.texture(depth_tex)), device_.bindless_index(ctx.texture(normal_tex)), layer_tex.valid() ? device_.bindless_index(ctx.texture(layer_tex)) : 0xFFFFFFFFu, 0, 0, 0, 0};
        BindlessWindowTracker windows(ctx.list, &window_switches_);
        for (const DecalGpu::Draw& d : gg.draws) {
            const GpuDecalMaterial* m = decal_materials_->record(d.material);
            if (m == nullptr || (m->flags & kDecalEmission) == 0) continue;
            const auto it = gg.pipelines.find(std::make_tuple(static_cast<int>(d.mesh ? Kind::EmissiveMesh : Kind::Emissive), gg.ldr ? 32 : 0, d.inside ? 1 : 0, static_cast<int>(samples)));
            if (it == gg.pipelines.end() || !it->second.valid()) continue;
            const Shader* fs_em = d.mesh ? (gg.ldr ? gg.fs_emissive_mesh_ldr.get() : gg.fs_emissive_mesh.get()) : (gg.ldr ? gg.fs_emissive_ldr.get() : gg.fs_emissive.get());
            if (fs_em == nullptr) continue;
            windows.use(decal_materials_->window(d.material));
            ctx.list.set_pipeline(it->second);
            binder.bind(ctx.list, d.mesh ? *gg.vs_mesh : *gg.vs, d.material);
            binder.bind(ctx.list, *fs_em, d.material);
            bind_pass_textures(ctx.list, *fs_em);
            std::uint32_t pc[8];
            std::memcpy(pc, push, sizeof pc);
            pc[0] = d.first;
            ctx.list.push_constants(std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t*>(pc), sizeof pc));
            if (d.mesh) {
                const GpuLod& lod = meshes_->mesh(d.mesh_index)->lods[0];
                ctx.list.set_vertex_buffer(0, lod.vertices, lod.vertex_offset);
                ctx.list.set_index_buffer(lod.indices, lod.index_type, lod.index_offset);
                ctx.list.draw_indexed(lod.index_count, d.count, 0, 0, 0);
            } else {
                ctx.list.draw(36, d.count, 0, 0);
            }
        }
    };
    (void)graph.add_pass(std::move(p));
}

}  // namespace jage::renderer
