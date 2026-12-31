// source: own, manual 15 "Pipelines at first use"
#pragma once
// A compiled shader stage of the renderer: the Slang result, its bindings and the RHI object.
#include <atomic>
#include <compare>
#include <map>
#include <memory>
#include <set>
#include <source_location>
#include <string>
#include <string_view>
#include <tuple>
#include <vector>

#include "jage/renderer/decals.hpp"
#include "jage/renderer/light_functions.hpp"
#include "jage/renderer/renderer.hpp"
#include "jage/rhi/rhi.hpp"
#include "jage/shaders/compiler.hpp"

namespace jage::renderer {
// Selects each draw's bindless window on change, returns the list to window 0 at the pass end; counts switches.
class BindlessWindowTracker {
public:
    BindlessWindowTracker(rhi::CommandList& list, std::atomic<std::uint32_t>* switches);
    ~BindlessWindowTracker();
    BindlessWindowTracker(const BindlessWindowTracker&) = delete;
    BindlessWindowTracker& operator=(const BindlessWindowTracker&) = delete;
    void use(std::uint32_t window);
private:
    rhi::CommandList& list_;
    std::atomic<std::uint32_t>* switches_;
    std::uint32_t current_ = rhi::kInvalidBindless;
};
struct Renderer::Shader {
    shaders::CompileResult result;
    std::vector<rhi::ShaderBinding> bindings;
    std::unique_ptr<rhi::ShaderObject> object;
    [[nodiscard]] std::uint32_t slot(std::string_view name) const { for (const rhi::ShaderBinding& b : bindings) if (b.name == name) return b.slot; return rhi::kNoParameterSlot; }
};
enum class StageSlot : std::uint8_t { Vs, VsCovered, Fs, FsMotion, FsDepth, FsLdr, FsCoverage, Dn, DnLayers, DnPlane, DnLayersPlane, ShadowVs, ShadowFs };
struct Renderer::StageRequest {
    std::string file, entry;
    rhi::ShaderStage stage = rhi::ShaderStage::Vertex;
    std::vector<std::string> defines, disabled_warnings;
    auto operator<=>(const StageRequest&) const = default;
};
struct Renderer::StageCache {
    std::map<StageRequest, std::shared_ptr<Shader>> map;
};
struct Renderer::ShadowStages {
    std::shared_ptr<Shader> vs, fs;
    bool ok = false;
};
// The stages of a program variant; a null dn has no DepthNormals pass, shadow stages live in MaterialProgram::shadow_variants.
struct Renderer::MaterialStages {
    std::shared_ptr<Shader> vs, fs, dn, shadow_vs, shadow_fs;
    std::shared_ptr<Shader> vs_covered;  // the forward pass's vertex stage where it draws several samples (JAGE_COVERED_INPUTS)
    std::shared_ptr<Shader> dn_layers;  // the depth-normals fragment with the rendering layers target (JAGE_PREPASS_LAYERS), on first use
    std::shared_ptr<Shader> dn_plane, dn_layers_plane;  // the same with the receiver's plane target (JAGE_PREPASS_PLANE), on first use
    std::shared_ptr<Shader> fs_motion;  // the forward fragment with the velocity and depth targets (JAGE_FORWARD_MOTION), on first use
    std::shared_ptr<Shader> fs_depth;   // the forward fragment with the depth target alone (JAGE_FORWARD_DEPTH), on first use
    std::shared_ptr<Shader> fs_ldr;     // the forward fragment for LDR output (JAGE_SCENE_LDR), on first use
    std::shared_ptr<Shader> fs_coverage;  // the forward fragment's clips alone (JAGE_FORWARD_COVERAGE), on first use
    [[nodiscard]] std::shared_ptr<Shader>& stage(StageSlot s) noexcept JAGE_LIFETIMEBOUND {
        return s == StageSlot::Vs ? vs : s == StageSlot::VsCovered ? vs_covered : s == StageSlot::Fs ? fs : s == StageSlot::FsMotion ? fs_motion : s == StageSlot::FsDepth ? fs_depth : s == StageSlot::FsLdr ? fs_ldr : s == StageSlot::FsCoverage ? fs_coverage : s == StageSlot::Dn ? dn : s == StageSlot::DnLayers ? dn_layers : s == StageSlot::DnPlane ? dn_plane : s == StageSlot::DnLayersPlane ? dn_layers_plane : s == StageSlot::ShadowVs ? shadow_vs : shadow_fs;
    }
    bool ok = false;
    bool layers_failed = false;  // dn_layers did not build: asked once
    bool plane_failed = false, layers_plane_failed = false;  // dn_plane, dn_layers_plane did not build: asked once
    bool motion_failed = false;  // fs_motion did not build: its draws keep the plain forward fragment
    bool depth_failed = false;   // fs_depth did not build: its draws keep the plain forward fragment
    bool ldr_failed = false;     // fs_ldr did not build: asked once
    bool coverage_failed = false;  // fs_coverage did not build: its draws shade as without it
    bool fallback = false;       // the shader pack lacks this variant: it draws through fallback_variant's stages
    std::uint8_t fallback_group = 0;     // with the form of the inputs the pack holds
    std::uint32_t fallback_variant = 0;  // Lit's every-path stages (0), a graph's opaque form its form with the clips, the world terrain's full lighting
    std::uint32_t variant = 0;   // the program variant these stages are
    std::uint8_t debug_group = 0;
};
struct Renderer::MaterialStagesOut {
    MaterialStages stages;
    std::vector<std::pair<StageRequest, std::shared_ptr<Shader>>> made_stages;
    struct Failure {
        MaterialPass pass = MaterialPass::Forward;
        bool missing = false;
        bool other_form = false;  // the pack holds the stages with the other form of their inputs
        std::string error;
    };
    Failure base, fragment;
    bool ok = false;
    std::unique_ptr<MaterialStagesOut> fallback;  // the stages a variant the pack lacks draws through, made with it
    std::uint8_t fallback_group = 0;
    std::uint32_t fallback_variant = 0;           // which ones: the first of fallback_variant_of's steps the pack holds, else its last
};
// a material program: its variants, compiled on first use
struct Renderer::MaterialProgram {
    std::map<std::pair<std::uint32_t, std::uint8_t>, MaterialStages> variants;
    std::map<std::uint32_t, ShadowStages> shadow_variants;  // own shadow caster stages keyed by shadow variant, independent of forward variants
    bool particle_streams = false;  // the particle vertex streams (AnimBlend at TEXCOORD2)
    bool graph = false;
    shadergraph::ShaderDomain domain = shadergraph::ShaderDomain::Mesh;
    std::uint32_t requirements = 0;
    std::string graph_label;
    std::string source_path;  // the generated file (the layers prepass compiles its fsDepthNormals once more)
    std::string shader;       // a graph program's shader name, which its materials name
    std::uint64_t order = 0;  // the opaque order's key: a library program's index, a graph's name hash past them
};
// The light shafts' kernel, its atlas and the frame camera's grid (light_shafts.cpp).
struct Renderer::LightShafts {
    Shader kernel, visibility, smooth;
    rhi::PipelineHandle pipeline, visibility_pipeline, smooth_pipeline;
    bool ok = false;
    std::uint32_t slot_camera = 0, slot_shadows = 0, slot_out = 0;
    std::uint32_t visibility_camera = 0, visibility_land = 0, visibility_out = 0, smooth_camera = 0, smooth_out = 0;
    LightShaftsBlock block;
    rhi::TextureHandle atlas;
    rhi::ResourceState state = rhi::ResourceState::Undefined;
    LightShaftsGrid made;   // the atlas' grid
    std::uint32_t atlases = 0;  // atlases made so far
    std::uint32_t used = 0;     // the last frame a camera's fog read the atlas in
    LightShaftsGrid frame;  // this camera's; slices 0: its fog reads no volume
    struct Push {
        float sun[4] = {0, 1, 0, 1};
        std::uint32_t entry = 0, shadowed = 0, map = 0, side = 0;
        FrameOverride::ShaftClouds clouds;
    } push;
    static_assert(sizeof(Push) == 128);
    rhi::OffFrameBuild build;
};
// The main light's shadow resolved once per pixel (sun_visibility.cpp): a texture per camera size, the frame camera's apart from the others'.
struct Renderer::SunVisibility {
    struct Target {
        rhi::TextureHandle texture[3]{};
        std::uint32_t used[3]{};
        rhi::ResourceState state[3] = {rhi::ResourceState::Undefined, rhi::ResourceState::Undefined, rhi::ResourceState::Undefined};
        std::uint32_t width = 0, height = 0, frame = 0;
        bool secondary = false;
        void release(rhi::Device& device) const { for (auto handle : texture) if (handle.valid()) device.destroy(handle); }
    };
    std::vector<Target> targets;
    unsigned extra = 0;  // bit 0 sky, bit 1 local
    bool sun = false;
    std::size_t target = 0;        // this camera's in `targets`, where it has a pass
    PostProgram* program = nullptr;  // null: this camera has no pass
    std::uint32_t kept = 120;      // frames a target waits unused, the graph's own count for its heap once a pass ran
};
// XeSS's input kernel (upscaler_xess_inputs.slang), made on first use.
struct Renderer::UpscalerXessInputs {
    Shader kernel, fallback;
    rhi::PipelineHandle pipeline, fallback_pipeline;
    bool ok = false;
    std::uint32_t slot_depth = 0, slot_mask = 0, slot_output = 0;
    rhi::OffFrameBuild build;
    XessContext* next = nullptr;
    std::uint32_t width = 0, height = 0;
    UpscalerMode mode = UpscalerMode::Quality;
    std::string refusal;
    rhi::OffFrameBuild prepare;
};

// The lamps in the fog (fog_lights.cpp): the kernel, the atlas the fog reads and two frames of the lamps at rest.
struct Renderer::FogLights {
    Shader kernel;
    rhi::PipelineHandle pipeline;
    bool ok = false;
    std::uint32_t slot_camera = 0, slot_lights = 0, slot_shadows = 0, slot_clusters = 0, slot_params = 0, slot_fog = 0, slot_out = 0, slot_rest = 0;
    rhi::TextureHandle atlas, rest[2];
    rhi::ResourceState state = rhi::ResourceState::Undefined, rest_state[2] = {rhi::ResourceState::Undefined, rhi::ResourceState::Undefined};
    FogLightsGrid made, frame;  // the textures' grid; this camera's, slices 0: its fog reads no volume
    struct Lamp { std::uint64_t digest = 0; std::uint32_t rest = 0, frame = 0; };
    std::unordered_map<std::uint64_t, Lamp> seen;
    std::vector<float> lamps;  // gLightFog
    std::uint64_t standing = 0;
    std::uint32_t last_frame = 0, current = 0, limit = 0, block[3] = {0, 0, 0};
    std::uint32_t used = 0;  // the last frame a camera's fog read the volume in
    schema::Vec3 eye{}, prev_eye{};
    float exposure = 0, gain = 1, weight = 0;
    bool history = false, write_history = false;  // the last frame's lamps at rest exist; this frame writes them
    rhi::OffFrameBuild build;
};
// A texture array of the lamps' cookies or IES profiles (light_layers.cpp): a slot a layer.
struct Renderer::LightArray {
    struct Slot { LightSource source; std::uint64_t used = 0; bool due = false; };  // used: the camera that read it last; due: its texels are not in the layer
    LightArrayShape shape;
    rhi::TextureHandle texture;
    rhi::ResourceState state = rhi::ResourceState::Common;
    std::uint32_t index = 0;
    bool refused = false;  // the device made no such array: said once, never asked again
    std::vector<Slot> slots;
    std::vector<LightSource> wanted;    // this camera's textures, each once
    std::vector<std::uint32_t> layers;  // and the layer of each, kNoLightLayer none
};
struct Renderer::LightLayers {
    LightArray cookies, profiles;
    Shader vs, fs;
    rhi::PipelineHandle pipelines[2];  // cookies, profiles
    std::uint64_t serial = 0;          // cameras with such lamps drawn
    bool failed = false, said = false;
};
// The depth pyramid's compute and fragment stages, made on first use.
struct Renderer::PyramidPipelines {
    Shader from_depth, from_level, from_samples;
    rhi::PipelineHandle depth_pipeline, level_pipeline, samples_pipeline;
    std::uint32_t depth_out = 0, depth_info = 0, level_out = 0, level_info = 0, samples_out = 0, samples_info = 0;
    std::uint32_t samples_depth = 0;  // the slots profile's gDepthSamples, read when samples_named
    bool samples_named = false;
    bool reported = false;
    bool failed = false;
    // Fragment mip-chain form (depth_pyramid_fragment.slang), keyed by target format (R32Float or R16Float).
    rhi::Format tex_format = rhi::Format::Unknown;
    Shader frag_vs, frag_copy, frag_reduce;
    rhi::PipelineHandle frag_copy_pipeline, frag_reduce_pipeline;
    bool tex_failed = false;
    bool tex_reported = false;
    std::string compute_error, tex_error;
    rhi::OffFrameBuild compute_build, tex_build;
};
struct Renderer::PostProgram {
    std::unique_ptr<Shader> vs, fs;  // none while `stages` is pending and after a build that failed
    rhi::LazyPipeline lazy;  // the pipeline at its first pass
    std::uint32_t slot_grading = 0, slot_curves = 0;
    std::string error;             // why the worker's build failed
    std::int64_t source_ns = 0;    // the file's modified time the failed build read
    mutable rhi::OffFrameBuild stages;  // both stages on the worker; not begun for a program its caller compiled
    [[nodiscard]] bool ready_off_frame() const { return !stages.pending() && lazy.ready_off_frame(); }
    [[nodiscard]] rhi::PipelineHandle pipeline() const { stages.finish(); return lazy.get(); }
};
// The frame camera's textures and counters of the temporal method (manual 15, "The resolve"); index `write` is this frame's.
struct Renderer::TemporalState {
    rhi::TextureHandle color[2], count[2], motion[2], depth[2];
    rhi::ResourceState color_state[2] = {}, count_state[2] = {}, motion_state[2] = {}, depth_state[2] = {};
    std::uint32_t width = 0, height = 0;
    std::uint32_t display_width = 0, display_height = 0;  // an upscaler's output size, 0 for the resolve
    UpscalerBackend upscaler = UpscalerBackend::None;    // the backend that owns the history; none: the resolve's own textures
    AaTemporalQuality quality = AaTemporalQuality::High;
    bool orthographic = false;
    std::uint32_t write = 0;
    std::uint32_t frames = 0;        // frames of the method since the last reset: the jitter's phase index
    std::uint32_t last_frame = 0;    // the renderer's frame serial of the method's last frame
    std::uint64_t world = 0;
    float pre_exposure = 1;          // the last frame's
    Mat4 to_previous, projection;    // the last frame's: its view space into the clip space before it, its projection without jitter
    bool resolved = false;           // the last frame of the method wrote its history
    bool reset = true;               // this frame reads no history
    bool prepared = false;           // prepare ran for this frame
    std::uint32_t resets = 0;
    std::uint32_t idle = 0;          // frame camera frames since the method's last
    std::uint64_t bytes = 0;
};
// A full-screen program: the file's own vsMain, else fullscreen_vs.slang; `where` names the call site in errors.
[[nodiscard]] std::unique_ptr<Renderer::PostProgram> make_post_program(rhi::Device& dev, std::string_view file, std::string_view entry, rhi::Format format, std::uint32_t samples, Renderer::Blend blend, std::string& error, std::source_location where = std::source_location::current());
[[nodiscard]] std::unique_ptr<Renderer::PostProgram> make_post_program(rhi::Device& dev, std::string_view file, std::string_view entry, const std::vector<std::string>& defines, rhi::Format format, std::uint32_t samples, Renderer::Blend blend, std::string& error, std::source_location where = std::source_location::current());
// the source path of a renderer shader `file`: the engine library's renderer directory, or a project path
[[nodiscard]] std::string renderer_shader_path(std::string_view file);
// The file a full-screen program takes its vertex stage from: its own when it declares vsMain, else fullscreen_vs.slang.
[[nodiscard]] std::string_view fullscreen_vertex_file(std::string_view file JAGE_LIFETIMEBOUND);
[[nodiscard]] bool create_shader_object(rhi::Device& dev, std::string_view file, std::string_view entry, rhi::ShaderStage stage, Renderer::Shader& out, std::string& error, bool on_first_use = false);

// Runs body(i) for every i below `count` on a few job threads, for the calls a driver answers slowly; returns when all ran.
void on_makers(const char* name, std::size_t count, const std::function<void(std::size_t)>& body);

// The request build_shader compiles: the census asks it without making the stage's object.
[[nodiscard]] shaders::CompileRequest shader_request(rhi::Device& dev, std::string_view file, std::string_view entry, rhi::ShaderStage stage, const std::vector<std::string>& defines, const std::vector<std::string>& disabled_warnings, std::source_location where, shaders::MetalQuadGuard quad_guard = shaders::MetalQuadGuard::Default);
// compiles one stage of a renderer shader: `file` relative to engine/shaders/library/renderer, or a path to any .slang file
[[nodiscard]] bool build_shader(rhi::Device& dev, std::string_view file, std::string_view entry, rhi::ShaderStage stage, Renderer::Shader& out, std::string& error, std::source_location where = std::source_location::current());
// the same with preprocessor defines ("NAME" or "NAME=VALUE")
[[nodiscard]] bool build_shader(rhi::Device& dev, std::string_view file, std::string_view entry, rhi::ShaderStage stage, const std::vector<std::string>& defines, Renderer::Shader& out, std::string& error, std::source_location where = std::source_location::current());
// the same with Slang warning numbers the compile turns off (`disabled_warnings`: the generated shader graphs' 30081 and 15205)
[[nodiscard]] bool build_shader(rhi::Device& dev, std::string_view file, std::string_view entry, rhi::ShaderStage stage, Renderer::Shader& out, std::string& error, const std::vector<std::string>& disabled_warnings, std::source_location where = std::source_location::current());
// with both
[[nodiscard]] bool build_shader(rhi::Device& dev, std::string_view file, std::string_view entry, rhi::ShaderStage stage, const std::vector<std::string>& defines, const std::vector<std::string>& disabled_warnings, Renderer::Shader& out, std::string& error, std::source_location where = std::source_location::current(), shaders::MetalQuadGuard quad_guard = shaders::MetalQuadGuard::Default);
// the world bounds of a mesh under a world matrix (the eight corners of its local box): GpuInstance::bounds_min/max
void world_bounds(const Mat4& world, const GpuMesh& mesh, float lo[4], float hi[4]) noexcept;
[[nodiscard]] float half_bits_to_float(std::uint16_t h) noexcept;
// A reflection probe's GPU state: its faces, source, chain and the realtime update in flight.
// A Baked probe's faces at the probe's size and in its format, rows at D3D12's 256-byte pitch.
struct StagedProbeFaces {
    std::shared_ptr<const assets::Image> image;
    std::uint32_t face = 0, pitch = 0;
    bool hdr = false, srgb = false;
    int shift = 0;
    std::vector<std::uint8_t> rows;
    std::atomic<bool> done{false};
};

// What a capture works in: its six faces, their octahedral mips, and the new chain of a probe whose old one is still shown.
struct Renderer::ProbeWork {
    std::uint32_t face_size = 0;
    rhi::Format faces_format = rhi::Format::Unknown;
    rhi::TextureHandle faces, source, staging;
    rhi::ResourceState faces_state = rhi::ResourceState::Common, source_state = rhi::ResourceState::Common, staging_state = rhi::ResourceState::Common;
    bool taken = false;
    std::uint32_t left_frame = 0;
    std::array<std::uint64_t, 3> submitted{};

    bool ready(const rhi::Device& device) const {
        for (std::size_t q = 0; q < submitted.size(); ++q)
            if (submitted[q] != 0 && device.completed_value(static_cast<rhi::QueueType>(q)) < submitted[q]) return false;
        return true;
    }
};

struct Renderer::ProbeGpu {
    std::uint32_t face_size = 0;
    rhi::Format faces_format = rhi::Format::Unknown;
    ProbeChainLayout layout;
    rhi::TextureHandle chain;
    rhi::ResourceState chain_state = rhi::ResourceState::Common;
    bool live = false;                 // a Realtime probe: its new chain is made beside the shown one
    ProbeWork* work = nullptr;         // from a capture's first step to its last
    std::uint64_t texture_id = 0;      // the atlas's texture identity: a new one evicts the cached probe
    std::uint32_t update_count = 0;
    bool has_content = false;
    ReflectionProbeType type = ReflectionProbeType::Baked;
    std::uint64_t content_key = 0;
    int capture_shift = 0;
    double capture_ev100 = 15;  // probe_frame_ev100 when the capture started
    float inverse_scale = 1;  // published with the completed chain
    // realtime updates
    int frame_step = -1;               // the schedule's next frame; -1 idle
    std::vector<std::vector<int>> plan;
    bool awoken = false, awaiting_meter = false, target_cleared = false;
    std::vector<std::uint32_t> renders;
    // beside the frames: a capture to come, the frame, the time and the environment it was asked with; `held`: its faces lacked something
    std::uint32_t ask = 0;
    std::uint64_t asked_frame = 0;
    std::int64_t asked_ns = 0;
    std::optional<std::uint32_t> environment;
    bool held = false;
    std::vector<std::weak_ptr<PipelineJob>> programs;  // what its faces lacked at their last draw; `passes`: a program of the engine's own passes too
    bool passes = false;
    // what its last capture was drawn from; `lacks`: something around it was on its way then or came since, and `quiet` frames had nothing more to come
    std::array<std::uint32_t, 12> view{};
    bool lacks = false;
    std::uint32_t quiet = 0;
    std::int64_t lacks_from_ns = 0, captured_ns = 0;
    // since when a render asked for waits for the ground around the probe; the last capture went without some of it, began before the host
    // told of any, or was the one that made such a picture good; a capture whose mode has changed before a frame could begin it
    std::int64_t ground_from_ns = 0;
    bool bare_ground = false, ground_unknown = false, ground_made_good = false, begun = false;
    // the cube of a Custom probe (step kStepSource draws it as a cube sky)
    std::uint32_t cube = 0;
    // a Baked probe's new faces, made on a worker, and the rows of them on the GPU
    std::shared_ptr<StagedProbeFaces> staged;
    std::uint32_t rows = 0;
    // `bare`: a frame was shown without content; then the content's share of the reflection grows from the sky's
    bool bare = false;
    std::int64_t fade_from_ns = 0;
    float share = 1;
    std::uint32_t fade_ask = 0;
};

// the decals' GPU state (decal_pass.cpp): shaders, pipelines, the persistent decal buffers and the frame's draws
struct Renderer::DecalGpu {
    std::unique_ptr<Shader> vs, vs_mesh, fs_dbuffer[3], fs_dbuffer_mesh[3], fs_emissive, fs_emissive_mesh, fs_emissive_ldr, fs_emissive_mesh_ldr;
    std::map<std::uint32_t, std::unique_ptr<Shader>> fs_screen_space, fs_screen_space_mesh;  // fsScreenSpace<V> and fsScreenSpaceMesh<V> by variant + flags, compiled on first use
    std::set<std::string, std::less<>> lacked;  // Screen Space entries the shader pack lacks
    std::uint32_t screen_space_variant = 0;  // the frame's
    std::map<std::pair<bool, std::uint32_t>, std::shared_ptr<PipelineJob>> pending_screen_space;  // by mesh and variant + flags: the form the frame's gi.bounce turned to
    bool ldr = false;
    std::map<std::tuple<int, int, int, int>, rhi::PipelineHandle> pipelines;  // kind, decal buffers (plus 16 with depth, plus 32 for LDR; Screen Space: its variant) or 0, cull (0 front, 1 back), samples
    std::map<std::tuple<int, int, int, int>, std::shared_ptr<PipelineJob>> pending;
    std::map<std::tuple<int, int, int, int>, rhi::PipelineHandle> turn_pipelines;  // those of a stencil turn (Renderer::StencilTurn)
    std::map<std::tuple<int, int, int, int>, std::shared_ptr<PipelineJob>> turn_pending;
    rhi::TextureHandle dbuffer[3];
    rhi::ResourceState dbuffer_state[3] = {rhi::ResourceState::Common, rhi::ResourceState::Common, rhi::ResourceState::Common};
    std::uint32_t width = 0, height = 0;
    // the frame
    struct Draw { bool mesh = false; std::uint32_t material = 0, first = 0, count = 0, mesh_index = 0; bool inside = false; };
    std::vector<GpuDecal> records;
    std::vector<Draw> draws;
    rhi::BufferHandle instances;
    DecalTechnique technique = DecalTechnique::DBuffer;
    DecalSettings settings;
    bool active = false;        // the feature prepared this frame and has draws
    bool emissive = false;      // a DBuffer decal adds emission
    bool depth = false;         // the frame has decal meshes: the DBuffer pass tests them against the prepass's depth buffer, the Screen Space pass against the forward depth
    std::uint32_t idle_frames = 0;  // frames since the decal buffers were last written (kDecalBufferIdleFrames)
    bool wrote_dbuffer = false;     // this frame writes the decal buffers
    std::uint32_t targets = 0;  // decal buffers this frame (DBuffer)
    std::uint32_t layers = 0;   // texture slots: the layers of the one decal buffer array in dbuffer[0]
    std::uint32_t samples = 1;
    // the queued decals' frame (QueuedDecalFeature): always Screen Space, scratch kept between frames
    struct QueuedItem { GpuDecal record; std::uint32_t material = 0; std::int32_t order = 0; std::uint32_t index = 0; bool inside = false; };
    std::vector<QueuedItem> queued_items;
    std::vector<GpuDecal> queued_records;
    std::vector<Draw> queued_draws;
    rhi::BufferHandle queued_instances;
    std::uint32_t queued_variant = 0;
    bool queued_active = false;
};

}  // namespace jage::renderer
