// source: own, manual 15 "Occlusion culling"

// Two-phase occlusion of the camera's draws (manual 15, "Occlusion culling"): occluders, prepass, depth pyramid, test, lists for the forward pass,
// the depth-normals prepass and the shadow views.
#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <map>
#include <memory>
#include <span>
#include <string_view>
#include <tuple>
#include <utility>

#include "jage/renderer/camera_depth.hpp"
#include "cull_stage.hpp"
#include "occlusion_walk.hpp"
#include "shader_internal.hpp"
#include "jage/core/diagnostics.hpp"
#include "jage/core/profiler.hpp"
#include "jage/renderer/renderer.hpp"

namespace jage::renderer {
namespace r = rhi;
namespace rg = rendergraph;

namespace {
using namespace occ;
// occlusion_receivers.slang's words: the camera's view-space solve, the slice distances, then per tested view its block
enum ReceiverWord : std::uint32_t { kRSolve = 0, kRSlices = 10, kRPixel = 37, kRSliceZ = 41, kRViews = 72, kRViewWords = 32 };
enum ReceiverViewWord : std::uint32_t { kVMatrix = 0, kVForward = 16, kVTileX = 20, kVTileY = 21, kVPad = 22, kVDepthPad = 23, kVTile = 24, kVAtlas = 25 };
constexpr std::uint32_t kFroxels = kOcclusionFroxelsX * kOcclusionFroxelsY * kOcclusionFroxelsZ;
constexpr std::uint32_t kReceiverAtlas = 4 * kOcclusionReceiverTile;  // 16 tiles of a view each
constexpr std::uint32_t kReceiverMaxLevel = std::countr_zero(kOcclusionReceiverTile);  // the last level inside a tile
constexpr std::uint32_t kBucketDepthNormals = 4;  // the CPU's mark of a tested draw the depth-normals prepass draws; the kernels ignore it
// a box is hidden when its nearest clip depth lies this far past the farthest occluder sample over its footprint (16 ulps at depth 1)
constexpr float kDepthMargin = 1.0f / 1048576.0f;
// an instance occludes in the prepass when its box spans this share of the larger image side or reaches the camera
constexpr float kOccluderShare = 1.0f / 64.0f;
// the eye moved this far or turned this much since the last frame: phase A draws every occluder
constexpr float kCutDistance = 2.0f, kCutCosine = 0.8660254f;

// the counts of one frame on their way back: per tested draw its arguments, then {tested, drawn, culled, phase two};
// then the depth-normals prepass's own counts per tested draw, then the shadow views' per tested shadow draw
struct OcclusionLate {
    r::BufferHandle buffer;
    std::uint64_t bytes = 0;
    std::vector<std::array<std::uint32_t, 2>> buckets;  // index count, flags
    std::vector<std::uint32_t> shadow_indices;          // per tested shadow draw its index count
    std::uint64_t dn_at = 0, shadow_at = 0, froxels_at = 0;  // byte offsets of the segments: the shadow views' counts and the froxels' marks
    bool pending = false, dn_own = false, dn_active = false;  // dn_active: the depth-normals prepass drew the test's lists
    std::shared_ptr<std::atomic<bool>> done, dn_done, shadow_done;
    r::LateReadback read;
};

struct LateApplied { bool shadows = false, dn_own = false; };
LateApplied apply_late(r::Device& device, RenderStats& stats, const OcclusionLate& lt) {
    LateApplied applied;
    const auto* w = static_cast<const std::uint32_t*>(device.map(lt.buffer));
    if (w == nullptr) return applied;
    const std::size_t n = lt.buckets.size();
    const std::uint32_t* counts = w + n * 3 * kArgWords;
    const bool dn_own = lt.dn_own && lt.dn_done && lt.dn_done->load(std::memory_order_acquire);
    const std::uint32_t* dn_counts = w + lt.dn_at / 4;
    for (std::size_t k = 0; k < n; ++k) {
        const std::uint64_t triangles = lt.buckets[k][0] / 3, phase_one = w[k * kArgWords + 1];
        const std::uint32_t* c = counts + k * kCountWords;
        if ((lt.buckets[k][1] & kBucketTested) != 0) {
            stats.occlusion_tested += c[0];
            stats.occlusion_culled += c[2];
            stats.occlusion_tested_triangles += triangles * c[0];
            stats.occlusion_culled_triangles += triangles * c[2];
            if (lt.dn_active && (lt.buckets[k][1] & kBucketDepthNormals) != 0) {
                const std::uint32_t culled = dn_own ? dn_counts[k * kCountWords + 2] : lt.dn_own ? 0u : c[2];
                stats.occlusion_depth_normals_culled += culled;
                stats.occlusion_depth_normals_culled_triangles += triangles * culled;
            }
        }
        stats.occlusion_phase_one += static_cast<std::uint32_t>(phase_one);
        stats.occlusion_phase_two += c[3];
        stats.occlusion_phase_one_triangles += triangles * phase_one;
    }
    applied.dn_own = dn_own;
    if (lt.shadow_done && lt.shadow_done->load(std::memory_order_acquire)) {
        const std::uint32_t* sc = w + lt.shadow_at / 4;
        for (std::size_t k = 0; k < lt.shadow_indices.size(); ++k) {
            const std::uint64_t triangles = lt.shadow_indices[k] / 3;
            stats.occlusion_shadow_casters_tested += sc[k * kCountWords];
            stats.occlusion_shadow_casters_culled += sc[k * kCountWords + 2];
            stats.occlusion_shadow_tested_triangles += triangles * sc[k * kCountWords];
            stats.occlusion_shadow_culled_triangles += triangles * sc[k * kCountWords + 2];
        }
        const std::uint32_t* fx = w + lt.froxels_at / 4;
        for (std::uint32_t f = 0; f < kFroxels; ++f) stats.occlusion_shadow_froxels += fx[f] != 0 ? 1u : 0u;
        applied.shadows = true;
    }
    device.unmap(lt.buffer);
    return applied;
}

bool make_buffer(r::Device& device, r::BufferHandle& buffer, std::uint64_t& capacity, std::uint64_t bytes, std::uint32_t usage, std::string_view name) {
    bytes = std::max<std::uint64_t>(bytes, 256);
    if (buffer.valid() && capacity >= bytes) return false;
    if (buffer.valid()) device.destroy(buffer);
    capacity = std::bit_ceil(bytes);
    r::BufferDesc bd;
    bd.size = capacity;
    bd.usage = usage;
    bd.memory = r::MemoryKind::Device;
    bd.name = name;
    buffer = device.create_buffer(bd);
    return true;
}
std::uint32_t fbits(float v) noexcept { return std::bit_cast<std::uint32_t>(v); }
std::span<const std::uint8_t> bytes_of(const std::vector<std::uint32_t>& v) noexcept { return {reinterpret_cast<const std::uint8_t*>(v.data()), v.size() * 4}; }

// column-major as Mat4, in double for the compositions the receivers' corners take
struct D4 {
    double m[16] = {1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1};
    [[nodiscard]] double at(int row, int col) const noexcept { return m[col * 4 + row]; }
    double& at(int row, int col) noexcept { return m[col * 4 + row]; }
};
D4 d4(const Mat4& a) noexcept { D4 r; for (int i = 0; i < 16; ++i) r.m[i] = static_cast<double>(a.m[i]); return r; }
D4 operator*(const D4& a, const D4& b) noexcept {
    D4 r;
    for (int row = 0; row < 4; ++row)
        for (int col = 0; col < 4; ++col) {
            double v = 0;
            for (int k = 0; k < 4; ++k) v += a.at(row, k) * b.at(k, col);
            r.at(row, col) = v;
        }
    return r;
}
// the general inverse by cofactors; a singular matrix gives the identity
// source: mesa-glu
D4 inverse(const D4& a) noexcept {
    const double* m = a.m;
    double inv[16];
    inv[0] = m[5] * m[10] * m[15] - m[5] * m[11] * m[14] - m[9] * m[6] * m[15] + m[9] * m[7] * m[14] + m[13] * m[6] * m[11] - m[13] * m[7] * m[10];
    inv[4] = -m[4] * m[10] * m[15] + m[4] * m[11] * m[14] + m[8] * m[6] * m[15] - m[8] * m[7] * m[14] - m[12] * m[6] * m[11] + m[12] * m[7] * m[10];
    inv[8] = m[4] * m[9] * m[15] - m[4] * m[11] * m[13] - m[8] * m[5] * m[15] + m[8] * m[7] * m[13] + m[12] * m[5] * m[11] - m[12] * m[7] * m[9];
    inv[12] = -m[4] * m[9] * m[14] + m[4] * m[10] * m[13] + m[8] * m[5] * m[14] - m[8] * m[6] * m[13] - m[12] * m[5] * m[10] + m[12] * m[6] * m[9];
    inv[1] = -m[1] * m[10] * m[15] + m[1] * m[11] * m[14] + m[9] * m[2] * m[15] - m[9] * m[3] * m[14] - m[13] * m[2] * m[11] + m[13] * m[3] * m[10];
    inv[5] = m[0] * m[10] * m[15] - m[0] * m[11] * m[14] - m[8] * m[2] * m[15] + m[8] * m[3] * m[14] + m[12] * m[2] * m[11] - m[12] * m[3] * m[10];
    inv[9] = -m[0] * m[9] * m[15] + m[0] * m[11] * m[13] + m[8] * m[1] * m[15] - m[8] * m[3] * m[13] - m[12] * m[1] * m[11] + m[12] * m[3] * m[9];
    inv[13] = m[0] * m[9] * m[14] - m[0] * m[10] * m[13] - m[8] * m[1] * m[14] + m[8] * m[2] * m[13] + m[12] * m[1] * m[10] - m[12] * m[2] * m[9];
    inv[2] = m[1] * m[6] * m[15] - m[1] * m[7] * m[14] - m[5] * m[2] * m[15] + m[5] * m[3] * m[14] + m[13] * m[2] * m[7] - m[13] * m[3] * m[6];
    inv[6] = -m[0] * m[6] * m[15] + m[0] * m[7] * m[14] + m[4] * m[2] * m[15] - m[4] * m[3] * m[14] - m[12] * m[2] * m[7] + m[12] * m[3] * m[6];
    inv[10] = m[0] * m[5] * m[15] - m[0] * m[7] * m[13] - m[4] * m[1] * m[15] + m[4] * m[3] * m[13] + m[12] * m[1] * m[7] - m[12] * m[3] * m[5];
    inv[14] = -m[0] * m[5] * m[14] + m[0] * m[6] * m[13] + m[4] * m[1] * m[14] - m[4] * m[2] * m[13] - m[12] * m[1] * m[6] + m[12] * m[2] * m[5];
    inv[3] = -m[1] * m[6] * m[11] + m[1] * m[7] * m[10] + m[5] * m[2] * m[11] - m[5] * m[3] * m[10] - m[9] * m[2] * m[7] + m[9] * m[3] * m[6];
    inv[7] = m[0] * m[6] * m[11] - m[0] * m[7] * m[10] - m[4] * m[2] * m[11] + m[4] * m[3] * m[10] + m[8] * m[2] * m[7] - m[8] * m[3] * m[6];
    inv[11] = -m[0] * m[5] * m[11] + m[0] * m[7] * m[9] + m[4] * m[1] * m[11] - m[4] * m[3] * m[9] - m[8] * m[1] * m[7] + m[8] * m[3] * m[5];
    inv[15] = m[0] * m[5] * m[10] - m[0] * m[6] * m[9] - m[4] * m[1] * m[10] + m[4] * m[2] * m[9] + m[8] * m[1] * m[6] - m[8] * m[2] * m[5];
    const double det = m[0] * inv[0] + m[1] * inv[4] + m[2] * inv[8] + m[3] * inv[12];
    D4 r;
    if (det == 0) return r;
    for (int i = 0; i < 16; ++i) r.m[i] = inv[i] / det;
    return r;
}
// The froxels' slices along the view: exponential from near to far, even steps for an orthographic camera.
std::array<double, kOcclusionFroxelsZ + 1> froxel_slices(float near_plane, float far_plane, bool ortho) noexcept {
    std::array<double, kOcclusionFroxelsZ + 1> d{};
    const double n = static_cast<double>(near_plane), f = std::max(static_cast<double>(far_plane), n * 1.0001);
    for (std::uint32_t k = 0; k <= kOcclusionFroxelsZ; ++k) {
        const double t = static_cast<double>(k) / kOcclusionFroxelsZ;
        d[k] = ortho ? n + (f - n) * t : n * std::pow(f / n, t);
    }
    d[0] = n;
    d[kOcclusionFroxelsZ] = f;
    return d;
}

// a depth test that hides what lies behind the forward pass's depth
bool depth_hides(const RenderState& rs) noexcept {
    if (rs.ztest == 0) return true;
    const std::uint32_t f = rs.ztest - 1;  // 1 to 4, Never, Less, Equal and LessEqual, hide what lies behind
    return f >= 1 && f <= 4;
}

// a draw whose hidden entries can be left out: its depth test hides what lies behind, its bounds hold what it draws
bool tested_bucket(const Bucket& b, std::uint32_t impostor_program) noexcept {
    if (b.program == impostor_program || b.outline) return false;  // an impostor's quad and an outline's shell reach past the box
    return depth_hides(unpack_render_state(b.render_state));
}
struct KernelBindings {
    r::BufferHandle frame, table, source, store, args, history, history_out, keys, draws;
    r::BufferHandle froxels{}, pyramid{};
    bool stamps = false;  // the kernels write history_out
};
// The barriers around and between the kernels that write lists; arguments and draw lists rest in IndirectArgument, the others in Common.
void list_barriers(r::CommandList& list, const KernelBindings& bind, bool from_rest, bool to_rest) {
    const auto state = [](bool rest, r::ResourceState resting) { return rest ? resting : r::ResourceState::ShaderWrite; };
    const auto barrier = [&](r::BufferHandle b, r::ResourceState resting) { return r::BufferBarrier{b, state(from_rest, resting), state(to_rest, resting)}; };
    const std::array<r::BufferBarrier, 4> all{barrier(bind.store, r::ResourceState::Common), barrier(bind.args, r::ResourceState::IndirectArgument), barrier(bind.draws, r::ResourceState::IndirectArgument),
                                              barrier(bind.history_out, r::ResourceState::Common)};
    list.barrier({}, std::span(all).first(bind.stamps ? 4u : 3u));
}
}  // namespace

struct Renderer::OcclusionState {
    std::array<std::unique_ptr<Shader>, kKernelCount> kernels;
    std::array<r::PipelineHandle, kKernelCount> pipelines;
    std::unique_ptr<Shader> fs_occluder, fs_occluded;
    PostProgram* pyramid_view = nullptr;
    std::uint32_t view_frame_slot = 0, view_pyramid_slot = 0;
    std::map<OcclusionKey, r::PipelineHandle> prepass;
    bool ready = false, auto_mode = false;
    std::uint64_t frames = 0;  // frames the renderer drew past captures, a camera's next one is the one after
    std::uint32_t seen_frame = 0;
    struct Camera {
        std::array<r::BufferHandle, 2> history;  // the slot stamps phase B wrote last frame, and this frame's
        std::uint64_t history_bytes = 0;
        std::uint32_t flip = 0;
        bool clear = false;
        std::uint32_t stamp = 0;
        std::uint64_t frame = 0;
        bool has_last = false;
        schema::Vec3 eye{}, forward{};
        std::vector<OcclusionLate> late;
        std::uint32_t submitted = kNone;
        std::uint64_t plant_probe = 0;
        bool plants_only = false;
        std::uint64_t paused_until = 0;  // Auto draws the camera without occlusion until this frame
        std::uint64_t shadows_paused_until = 0, dn_paused_until = 0;  // Auto leaves the shadow views and the prepass's own test out until this frame
    };
    std::map<std::uint64_t, Camera> cameras;
    r::BufferHandle args, draws_a, draws_b, dummy;
    std::uint64_t args_bytes = 0, draws_a_bytes = 0, draws_b_bytes = 0, dummy_bytes = 0;
    // the frame
    std::uint64_t camera = 0;
    std::uint32_t buckets = 0, width = 0, height = 0;
    bool cut = false, culled_list = false;
    std::vector<std::uint32_t> table, places, camera_buckets, keys_a, keys_b, run_a_of;
    std::vector<DrawRun> runs_a, runs_b;
    std::uint64_t ranges_a_at = 0, ranges_b_at = 0;
    struct Draw { std::uint32_t bucket = 0, k = 0, run = kNone; r::PipelineHandle pipeline; };
    std::vector<Draw> prepass_draws, culled_draws, terrain;
    DepthPyramid pyramid;
    r::BufferHandle frame_words;
    r::OffFrameBuild build;
    std::vector<std::uint32_t> frame;  // this frame's camera words
    // the shadow views: the froxels the camera reaches, the receivers' atlas, per tested view its words for csTest
    std::unique_ptr<Shader> vs_receivers, fs_receivers;
    r::PipelineHandle receivers_pipeline;
    std::uint32_t receivers_froxels_slot = 0, receivers_words_slot = 0;
    r::BufferHandle froxels, shadow_args, shadow_draws;
    std::uint64_t froxels_bytes = 0, shadow_args_bytes = 0, shadow_draws_bytes = 0;
    struct ShadowTest { std::uint32_t view = 0, first = 0, count = 0; float reach = 0; };
    std::vector<ShadowTest> shadow_tests;
    std::vector<std::uint32_t> shadow_table, shadow_places, shadow_of_test, shadow_keys;
    std::vector<DrawRun> shadow_runs;
    std::uint64_t shadow_ranges_at = 0, shadow_list_base = 0, shadow_entries = 0;
    std::uint32_t shadow_count = 0;
    bool shadow_auto = false;
    // the depth-normals prepass's own test at one sample where the forward pass multisamples
    bool dn_own = false, dn_auto = false;
    r::BufferHandle dn_args, dn_draws;
    std::uint64_t dn_args_bytes = 0, dn_draws_bytes = 0, dn_ranges_at = 0, dn_list_base = 0;
    std::vector<std::uint32_t> dn_keys;
    std::vector<DrawRun> dn_runs;
    std::vector<r::PipelineHandle> dn_prepass;  // per prepass draw its pipeline at one sample
    DepthPyramid dn_pyramid;
    std::uint64_t camera_args_bytes = 0;  // the camera's arguments and counts, the late buffer's first segment
    ListWalk walk, shadow_walk;  // the lists' steps: the camera's walk serves phase A, phase B and the prepass's own test

    void bind(r::CommandList& list, Kernel k, const KernelBindings& b) const;
    // `groups` groups of the walk from `first` on, a step each
    void run_steps(r::CommandList& list, Kernel k, const ListWalk& w, std::uint32_t first, std::uint32_t groups, const KernelBindings& b) const { run(list, k, {w.at + first, groups, w.slots, 0}, b); }
    void place(r::CommandList& list, const ListWalk& w, bool test, const KernelBindings& b) const { place_steps(w, test, [&](Kernel k, const WalkPush& push) { run(list, k, push, b); }); }
    void run(r::CommandList& list, Kernel k, const WalkPush& push, const KernelBindings& b) const {
        if (push.groups == 0) return;
        bind(list, k, b);
        dispatch_rows(list, push);
        list_barriers(list, b, false, false);
    }
    void run_draws(r::CommandList& list, std::uint32_t runs, const KernelBindings& b) const {
        if (runs == 0) return;
        bind(list, kRuns, b);
        list.dispatch(runs, 1, 1);
        list_barriers(list, b, false, false);
    }
};
void Renderer::OcclusionState::bind(r::CommandList& list, Kernel k, const KernelBindings& b) const {
    list.set_pipeline(pipelines[k]);
    const std::pair<std::string_view, r::BufferHandle> buffers[] = {
        {"gOccFrame", b.frame}, {"gOccBuckets", b.table}, {"gOccSourceArgs", b.source}, {"gOccStore", b.store}, {"gOccArgs", b.args}, {"gOccHistory", b.history},
        {"gOccHistoryOut", b.history_out}, {"gOccRunKeys", b.keys}, {"gOccDraws", b.draws}, {"gOccFroxels", b.froxels}, {"gOccPyramid", b.pyramid}};
    for (const r::ShaderBinding& s : kernels[k]->bindings)
        for (const auto& [name, buffer] : buffers)
            if (s.name == name && buffer.valid()) list.set_parameter_buffer(r::BindingKind::StorageBuffer, s.slot, buffer, 0);
}
void Renderer::OcclusionStateFree::operator()(OcclusionState* s) const noexcept { delete s; }

bool occlusion_capable(const rhi::Capabilities& caps) noexcept {
    return caps.compute && caps.compute_buffers && caps.max_compute_invocations >= kStepEntries && caps.max_compute_storage_blocks >= kMostBuffers;
}

void Renderer::occlusion_init() {
    if (!occlusion_) occlusion_.reset(new OcclusionState);
}

// An automatic camera prepares the kernels even with a small store.
void Renderer::occlusion_build() {
    OcclusionState& o = *occlusion_;
    if (o.build.done()) return;
    (void)o.build.ready(device_, [this] {
        OcclusionState& st = *occlusion_;
        const r::Capabilities& caps = device_.capabilities();
        if (!occlusion_capable(caps)) return;
        std::string error;
        const auto fail = [&] { core::emit(core::Severity::Error, "renderer", "occlusion culling: " + error + "; the camera draws without it"); };
        for (std::uint32_t k = 0; k < kKernelCount; ++k) {
            st.kernels[k] = std::make_unique<Shader>();
            if (!build_shader(device_, "occlusion.slang", kKernels[k], r::ShaderStage::Compute, *st.kernels[k], error)) return fail();
            r::ComputePipelineDesc cd;
            cd.compute = st.kernels[k]->object.get();
            cd.name = kKernels[k];
            st.pipelines[k] = device_.create_compute_pipeline(cd);
            if (!st.pipelines[k].valid()) { error = std::string(kKernels[k]) + " pipeline failed"; return fail(); }
        }
        st.fs_occluder = std::make_unique<Shader>();
        st.fs_occluded = std::make_unique<Shader>();
        if (!build_shader(device_, "occlusion_prepass.slang", "fsOccluder", r::ShaderStage::Fragment, *st.fs_occluder, error)) return fail();
        if (!build_shader(device_, "occlusion_prepass.slang", "fsOccluded", r::ShaderStage::Fragment, *st.fs_occluded, error)) return fail();
        st.vs_receivers = std::make_unique<Shader>();
        st.fs_receivers = std::make_unique<Shader>();
        if (!build_shader(device_, "occlusion_receivers.slang", "vsReceivers", r::ShaderStage::Vertex, *st.vs_receivers, error)) return fail();
        if (!build_shader(device_, "occlusion_receivers.slang", "fsReceivers", r::ShaderStage::Fragment, *st.fs_receivers, error)) return fail();
        st.receivers_froxels_slot = st.vs_receivers->slot("gOccFroxels");
        st.receivers_words_slot = st.vs_receivers->slot("gOccReceivers");
        r::GraphicsPipelineDesc pd;
        pd.vertex = st.vs_receivers->object.get();
        pd.fragment = st.fs_receivers->object.get();
        pd.raster.cull = r::CullMode::None;
        pd.color_count = 1;
        pd.color_formats[0] = r::Format::R32Float;
        pd.depth_format = r::Format::D32Float;
        pd.depth.test = true;
        pd.depth.write = true;
        pd.depth.compare = r::CompareOp::Greater;
        pd.samples = 1;
        pd.name = "renderer-occlusion-receivers";
        st.receivers_pipeline = device_.create_graphics_pipeline(pd);
        if (!st.receivers_pipeline.valid()) { error = "the receivers' pipeline failed"; return fail(); }
        st.ready = true;
    });
}

void Renderer::ask_occlusion() {
    for (const char* kernel : kKernels) (void)ask_shader("occlusion.slang", kernel, r::ShaderStage::Compute);
    (void)ask_shader("occlusion_prepass.slang", "fsOccluder", r::ShaderStage::Fragment);
    (void)ask_shader("occlusion_prepass.slang", "fsOccluded", r::ShaderStage::Fragment);
    (void)ask_shader("occlusion_receivers.slang", "vsReceivers", r::ShaderStage::Vertex);
    (void)ask_shader("occlusion_receivers.slang", "fsReceivers", r::ShaderStage::Fragment);
    (void)ask_fullscreen("occlusion_view.slang", "fsPyramidView");
    ask_depth_pyramid();
}

void Renderer::drain_occlusion_pending() {
    if (!occlusion_) { pending_occlusion_.clear(); return; }
    for (auto& [k, job] : pending_occlusion_) {
        if (r::PipelineHandle made; finish_pending_job(job, made)) occlusion_->prepass[k] = made;
        else occlusion_->prepass.erase(k);
    }
    pending_occlusion_.clear();
}

void Renderer::occlusion_retire_program(std::uint32_t program) {
    for (auto it = pending_occlusion_.begin(); it != pending_occlusion_.end();) {
        if (it->first.program != program) { ++it; continue; }
        if (it->second != nullptr) retired_jobs_.push_back(std::move(it->second));
        it = pending_occlusion_.erase(it);
    }
    if (!occlusion_) return;
    for (auto it = occlusion_->prepass.begin(); it != occlusion_->prepass.end();) {
        if (it->first.program != program) { ++it; continue; }
        if (it->second.valid()) device_.destroy(it->second);
        it = occlusion_->prepass.erase(it);
    }
}

void Renderer::occlusion_release() {
    if (!occlusion_) return;
    OcclusionState& o = *occlusion_;
    o.build.reset();
    pending_occlusion_.clear();
    for (r::PipelineHandle& p : o.pipelines) if (p.valid()) { device_.destroy(p); p = {}; }
    if (o.receivers_pipeline.valid()) { device_.destroy(o.receivers_pipeline); o.receivers_pipeline = {}; }
    for (auto& [k, p] : o.prepass) if (p.valid()) device_.destroy(p);
    o.prepass.clear();
    occlusion_forget_cameras();
    for (r::BufferHandle* b : {&o.args, &o.draws_a, &o.draws_b, &o.dummy, &o.froxels, &o.shadow_args, &o.shadow_draws, &o.dn_args, &o.dn_draws}) if (b->valid()) { device_.destroy(*b); *b = {}; }
    destroy_depth_pyramid();
    occlusion_.reset();
}

// A new world: no camera's history names the same renderers.
void Renderer::occlusion_forget_cameras() {
    if (!occlusion_) return;
    for (auto& [id, cam] : occlusion_->cameras) {
        for (const r::BufferHandle b : cam.history) if (b.valid()) device_.destroy(b);
        for (OcclusionLate& lt : cam.late) if (lt.buffer.valid()) device_.destroy(lt.buffer);
    }
    occlusion_->cameras.clear();
}

void Renderer::occlusion_ensure_built() {
    if (occlusion_ && !occlusion_->build.done()) {
        occlusion_build();
        occlusion_->build.wait();
        std::string err;
        (void)depth_pyramid_pipelines(err);
    }
}


// The prepass writes depth alone and the device resolves its samples to the farthest.
bool Renderer::occlusion_resolves(std::uint32_t samples) const noexcept { return samples > 1 && camera_depth(device_).can_resolve(device_.capabilities()); }

r::PipelineHandle Renderer::occlusion_pipeline(const OcclusionKey& key) {
    if (!occlusion_) return {};
    OcclusionState& o = *occlusion_;
    if (!o.build.done() || !o.ready) return {};
    if (const auto it = o.prepass.find(key); it != o.prepass.end()) {
        if (!it->second.valid() && warming_) if (const auto p = pending_occlusion_.find(key); p != pending_occlusion_.end() && take_made(p->second, it->second)) pending_occlusion_.erase(p);
        return it->second;
    }
    if (pipeline_maker_ != nullptr && !warming_ && !capture_waits()) return {};
    if (material_stages(key.program, key.variant) == nullptr && stages_in_making(key.program, key.variant)) return {};
    count_pipeline_build();
    const std::string cause = std::string(key.culled_view ? "occlusion culled view of program " : "occlusion prepass of program ") + std::to_string(key.program) + " variant " + std::to_string(key.variant) + " layout " + std::to_string(key.layout);
    const r::ObjectCause asked(cause);
    r::GraphicsPipelineDesc pd;
    pd.color_count = 1;
    pd.samples = key.samples;
    const bool depth_only = !key.culled_view && occlusion_resolves(key.samples);
    if (key.culled_view) {
        pd.color_formats[0] = r::Format::RGBA16Float;
        pd.depth_format = r::Format::Unknown;
        pd.blend[0].enabled = true;
        pd.blend[0].src_color = r::BlendFactor::SrcAlpha;
        pd.blend[0].dst_color = r::BlendFactor::OneMinusSrcAlpha;
        pd.blend[0].src_alpha = r::BlendFactor::Zero;
        pd.blend[0].dst_alpha = r::BlendFactor::One;
        pd.name = "renderer-occlusion-culled";
    } else {
        if (depth_only) pd.color_count = 0;
        else pd.color_formats[0] = r::Format::R32Float;
        pd.depth_format = r::Format::D32Float;
        pd.depth.test = true;
        pd.depth.write = true;
        pd.depth.compare = camera_depth(device_).nearer_equal();
        pd.name = "renderer-occlusion-prepass";
    }
    pd.raster.front = key.flipped ? r::FrontFace::Clockwise : r::FrontFace::CounterClockwise;
    const r::PipelineHandle p = make_material_vertex_pipeline(key.program, key.variant, key.cull, key.layout, depth_only ? nullptr : (key.culled_view ? o.fs_occluded : o.fs_occluder).get(), pd, cause, pending_occlusion_[key]);
    if (pending_occlusion_[key] == nullptr) pending_occlusion_.erase(key);
    o.prepass[key] = p;
    return p;
}

r::PipelineHandle Renderer::occlusion_pipeline(const Bucket& b, std::uint32_t samples, bool culled_view) {
    return occlusion_pipeline(OcclusionKey{b.program, without_sun_read(b.variant) & ~(static_cast<std::uint32_t>(kLitDebug | kLitShore | kLitBounce) | lying_bits(b.program)), unpack_render_state(b.render_state).cull, b.layout, samples, culled_view, b.flipped});
}

void Renderer::occlusion_plan(const RenderSettings& settings, std::uint32_t samples) {
    occlusion_active_ = false;
    occlusion_entries_ = 0;
    occlusion_of_.clear();
    occlusion_runs_.clear();
    stats_.occlusion = stats_.occlusion_cut = stats_.occlusion_paused = false;
    stats_.occlusion_buckets = stats_.occlusion_prepass_draws = stats_.occlusion_pyramid_levels = 0;
    stats_.occlusion_tested = stats_.occlusion_culled = stats_.occlusion_phase_one = stats_.occlusion_phase_two = 0;
    stats_.occlusion_tested_triangles = stats_.occlusion_culled_triangles = stats_.occlusion_phase_one_triangles = 0;
    occlusion_extra_entries_ = 0;
    occlusion_dn_active_ = occlusion_shadows_active_ = false;
    occlusion_shadow_of_.clear();
    occlusion_shadow_runs_.clear();
    occlusion_dn_runs_.clear();
    stats_.occlusion_shadows = stats_.occlusion_shadows_paused = stats_.occlusion_depth_normals = stats_.occlusion_depth_normals_own = false;
    stats_.occlusion_shadow_views = stats_.occlusion_shadow_buckets = stats_.occlusion_shadow_froxels = stats_.occlusion_shadow_casters_tested = stats_.occlusion_shadow_casters_culled = 0;
    stats_.occlusion_shadow_tested_triangles = stats_.occlusion_shadow_culled_triangles = 0;
    stats_.occlusion_depth_normals_culled = 0;
    stats_.occlusion_depth_normals_culled_triangles = 0;
    if (!occlusion_ || !cull_) return;
    OcclusionState& o = *occlusion_;
    const core::ScopedZone zone("occlusion-plan", "renderer");
    if (!capturing_ && o.seen_frame != frame_) {
        o.seen_frame = frame_;
        ++o.frames;
        // cameras that stopped rendering give their history and readback buffers back
        for (auto it = o.cameras.begin(); it != o.cameras.end();) {
            if (o.frames - it->second.frame <= 256) { ++it; continue; }
            for (const r::BufferHandle b : it->second.history) if (b.valid()) device_.destroy(b);
            for (OcclusionLate& lt : it->second.late) if (lt.buffer.valid()) device_.destroy(lt.buffer);
            it = o.cameras.erase(it);
        }
    }
    const Occlusion mode = settings.occlusion;
    const VegetationFeedback plants = !capturing_ && vegetation_source_ ? vegetation_source_->feedback() : VegetationFeedback{};
    bool wanted = mode == Occlusion::On || (mode == Occlusion::Auto && (store_live_ >= kOcclusionAutoRecords || plants.triangles >= kOcclusionAutoTriangles));
    o.auto_mode = mode == Occlusion::Auto;
    const std::uint64_t id = cull_->camera_id;
    const auto previous = o.cameras.find(id);
    if (wanted && o.auto_mode && previous != o.cameras.end() && previous->second.plants_only &&
        plants.probe > previous->second.plant_probe && plants.hidden < kOcclusionAutoTriangles) {
        previous->second.plant_probe = plants.probe;
        previous->second.paused_until = o.frames + kOcclusionAutoPause;
    }
    if (wanted && o.auto_mode && previous != o.cameras.end() && o.frames < previous->second.paused_until) {
        wanted = false;
        stats_.occlusion_paused = true;
    }
    bool pyramid_ok = false;
    if (wanted || (mode == Occlusion::Auto && (!o.build.done() || !pyramid_ || !pyramid_->compute_build.done()))) {
        if (!o.build.done()) {
            const bool warming = warming_;
            warming_ = true;
            occlusion_build();
            warming_ = warming;
        }
        if (o.build.done() && o.ready) {
            std::string perr;
            pyramid_ok = depth_pyramid_pipelines(perr);
            if (!pyramid_ok && !perr.empty() && !pyramid_->reported) {
                core::emit(core::Severity::Error, "renderer", "occlusion culling: " + perr + "; the camera draws without it");
                pyramid_->reported = true;
            }
        }
    }
    if (!wanted || !o.build.done() || !o.ready || !pyramid_ok || capturing_ || !camera_.camera.occlusion_culling || !settings.indirect || frozen_ || buckets_.empty()) {
        // a camera that stops culling drops its counts in flight
        if (previous != o.cameras.end()) for (OcclusionLate& lt : previous->second.late) lt.pending = false;
        return;
    }
    OcclusionState::Camera& cam = o.cameras[id];
    // the counts of a frame the device finished: the frames in flight late
    if (cam.late.size() < static_cast<std::size_t>(device_.frames_in_flight()) + 1) cam.late.resize(static_cast<std::size_t>(device_.frames_in_flight()) + 1);
    // the slots of frames already submitted ask for their counts; a slot is read on its turn once the device answered
    for (OcclusionLate& lt : cam.late) if (lt.pending && lt.done && lt.done->load(std::memory_order_acquire)) lt.read.ask(device_, lt.buffer);
    {
        OcclusionLate& lt = cam.late[frame_ % cam.late.size()];
        const bool ran = lt.pending && lt.done && lt.done->load(std::memory_order_acquire);
        if (ran && lt.read.ready(device_)) {
            const LateApplied applied = apply_late(device_, stats_, lt);
            if (o.auto_mode && stats_.occlusion_culled_triangles + plants.hidden < kOcclusionAutoTriangles) cam.paused_until = o.frames + 1 + kOcclusionAutoPause;
            if (applied.shadows && settings.occlusion_shadows == Occlusion::Auto && stats_.occlusion_shadow_culled_triangles < kOcclusionAutoTriangles) cam.shadows_paused_until = o.frames + 1 + kOcclusionAutoPause;
            if (applied.dn_own && settings.occlusion_depth_normals == Occlusion::Auto && stats_.occlusion_depth_normals_culled_triangles < kOcclusionAutoTriangles) cam.dn_paused_until = o.frames + 1 + kOcclusionAutoPause;
        }
        if (!ran || !lt.read.open(device_)) { lt.pending = false; lt.read.clear(); }
    }
    // the tested draws: every camera bucket that draws a list of store records; after-depth-copy opaques are not occluders
    const std::size_t first_after_depth = static_cast<std::size_t>(std::find_if(buckets_.begin(), buckets_.end(), [](const Bucket& b) {
        return b.transparent || material_is_after_depth_copy(b.transparent, b.queue);
    }) - buckets_.begin());
    o.culled_list = settings.debug_view == 19;
    o.table.clear();
    o.places.clear();
    o.camera_buckets.clear();
    o.terrain.clear();
    occlusion_of_.assign(buckets_.size(), kRunNone);
    std::uint64_t total = 0;
    warming_ = true;
    for (std::size_t i = 0; i < buckets_.size(); ++i) {
        const Bucket& b = buckets_[i];
        if (i < first_after_depth && b.program == kTerrainProgram && b.draw_buffer.valid() && !b.count_args.valid() && b.instance_count != 0) {
            const GpuMaterial* rec = materials_->record(b.material);
            if (rec && material_is_occlusion_occluder(b.program, *rec, b.transparent, b.queue, unpack_render_state(b.render_state), b.stencil_state) &&
                pipeline(frame_forward_key(b, samples)).valid()) {
                const r::PipelineHandle pipe = occlusion_pipeline(b, samples, false);
                if (pipe.valid()) o.terrain.push_back({static_cast<std::uint32_t>(i), kNone, kNone, pipe});
            }
            continue;
        }
        if (b.cull_key == kNone || b.procedural || b.draw_buffer.valid() || b.index_count != 0) continue;
        const std::uint64_t capacity = b.gpu_arg != kNone ? cull_->camera.regions[b.cull_key].high : b.instance_count;
        const GpuMesh* mesh = meshes_->mesh(b.mesh);
        if (capacity == 0 || mesh == nullptr || b.lod >= mesh->lods.size()) continue;
        std::uint32_t flags = tested_bucket(b, kImpostorProgram) ? kBucketTested : 0u;
        const RenderState rs = unpack_render_state(b.render_state);
        const GpuMaterial* rec = materials_->record(b.material);
        if (b.depth_normals) flags |= kBucketDepthNormals;
        if (i < first_after_depth && (flags & kBucketTested) != 0 && rec != nullptr && material_is_occlusion_occluder(b.program, *rec, b.transparent, b.queue, rs, b.stencil_state)) {
            const OcclusionKey okey{b.program, without_sun_read(b.variant) & ~(static_cast<std::uint32_t>(kLitDebug | kLitShore | kLitBounce) | lying_bits(b.program)), rs.cull, b.layout, samples, false, b.flipped};
            const std::size_t known = o.prepass.size();
            // the forward pass leaves a draw out until its own program is made: its depth would hide what shows there
            if (occlusion_pipeline(okey).valid() && !b.undrawn && forward_made(b, pipeline_key(b, samples, b.form, !frame_scene_hdr_, blended_motion_))) flags |= kBucketOccluder;
            if (o.prepass.size() != known) {
                const FeatureCensus occ_scene{stats_.dbuffer, prepass_wants_layers_, shore_frame(), snow_frame(), wet_frame(), terrain_sample_cells_};
                check_occlusion_key_in_census(b, settings, occ_scene, okey);
            }
        }
        if (flags == 0) continue;
        if (o.culled_list) (void)occlusion_pipeline(b, 1, true);
        occlusion_of_[i] = static_cast<std::uint32_t>(o.places.size());
        o.places.push_back(static_cast<std::uint32_t>(total));
        o.camera_buckets.push_back(static_cast<std::uint32_t>(i));
        o.table.insert(o.table.end(), {0u, 0u, static_cast<std::uint32_t>(total), flags, mesh->lods[b.lod].index_count, b.first_index, b.base_vertex, 0u});
        total += capacity;
    }
    if (settings.debug_view == 18 && o.pyramid_view == nullptr) {
        std::string error;
        o.pyramid_view = fullscreen_program("occlusion_view.slang", "fsPyramidView", r::Format::RGBA16Float, 1, Blend::None, error);
        if (o.pyramid_view == nullptr) core::emit(core::Severity::Error, "renderer", "occlusion pyramid view: " + error);
    }
    warming_ = false;
    o.buckets = static_cast<std::uint32_t>(o.places.size());
    occlusion_phases_ = o.culled_list ? 3u : 2u;
    // the lists stay inside the storage binding's reach, with the store's records behind them
    const bool terrain_only = o.buckets == 0 && !o.terrain.empty() &&
                              (plants.active || (mode == Occlusion::On && plants.triangles != 0));
    if ((!terrain_only && total == 0) || total * occlusion_phases_ >= (1ull << 28) || !store_fits(total * occlusion_phases_)) {
        occlusion_of_.assign(buckets_.size(), kRunNone);
        return;
    }
    // a cut: no history, a store that moves its slots, a jump or a fast turn of the eye
    const schema::Vec3 eye = camera_.world.transform_point({0, 0, 0});
    const schema::Vec4 ahead = camera_.world.transform({0, 0, -1, 0});
    schema::Vec3 forward{ahead.x, ahead.y, ahead.z};
    const float len = std::sqrt(forward.x * forward.x + forward.y * forward.y + forward.z * forward.z);
    if (len > 0) { forward.x /= len; forward.y /= len; forward.z /= len; }
    const float dx = eye.x - cam.eye.x, dy = eye.y - cam.eye.y, dz = eye.z - cam.eye.z;
    const float turn = forward.x * cam.forward.x + forward.y * cam.forward.y + forward.z * cam.forward.z;
    // a reference frame's own entry follows on from the reference frame before it in the same frame
    const bool follows = cam.frame + 1 == o.frames || (reference_frame_ && cam.has_last && cam.frame == o.frames);
    o.cut = frame_cut_ || !cam.has_last || !follows || store_remake_ || dx * dx + dy * dy + dz * dz > kCutDistance * kCutDistance || turn < kCutCosine;
    cam.plants_only = terrain_only;
    cam.plant_probe = plants.probe;
    cam.has_last = true;
    cam.eye = eye;
    cam.forward = forward;
    cam.frame = o.frames;
    o.camera = id;
    o.width = settings.width;
    o.height = settings.height;
    occlusion_entries_ = total;
    occlusion_active_ = true;
    stats_.occlusion = true;
    stats_.occlusion_cut = o.cut;
    stats_.occlusion_buckets = o.buckets;
    occlusion_depth_normals_plan(settings, samples);
    if (!terrain_only) occlusion_shadow_plan(settings);
    else if (samples > 1) occlusion_dn_active_ = o.dn_own = false;
    // the extra lists stay inside the storage binding's reach too, else the prepass and the shadow views draw their own
    const std::uint64_t all = total * occlusion_phases_ + occlusion_extra_entries_;
    if (occlusion_extra_entries_ != 0 && (all >= (1ull << 28) || !store_fits(all))) {
        occlusion_extra_entries_ = 0;
        if (o.dn_own) { occlusion_dn_active_ = false; o.dn_own = false; }
        occlusion_shadows_active_ = false;
        occlusion_shadow_of_.assign(shadow_buckets_.size(), kRunNone);
    }
    o.shadow_list_base = occlusion_entries_ * occlusion_phases_ + (o.dn_own ? occlusion_entries_ : 0);
    o.dn_list_base = occlusion_entries_ * occlusion_phases_;
    stats_.occlusion_shadows = occlusion_shadows_active_;
    stats_.occlusion_shadow_views = occlusion_shadows_active_ ? static_cast<std::uint32_t>(o.shadow_tests.size()) : 0u;
    stats_.occlusion_shadow_buckets = occlusion_shadows_active_ ? o.shadow_count : 0u;
}

// The depth-normals prepass draws the occlusion test's lists where every occluder draws in it too: at the forward pass's one sample phase B's,
// else lists of its own from a test against a pyramid of phase A at one sample (a bound at the forward pass's samples says nothing of the pixel centre).
void Renderer::occlusion_depth_normals_plan(const RenderSettings& settings, std::uint32_t samples) {
    OcclusionState& o = *occlusion_;
    o.dn_own = false;
    o.dn_auto = settings.occlusion_depth_normals == Occlusion::Auto;
    if (settings.occlusion_depth_normals == Occlusion::Off) return;
    // every occluder draws in the prepass too, else what it hides there would show
    const bool warming = warming_;
    warming_ = true;
    bool all = true;
    for (std::uint32_t k = 0; k < o.buckets && all; ++k) {
        if ((o.table[k * kBucketWords + 3] & kBucketOccluder) == 0) continue;
        const Bucket& b = buckets_[o.camera_buckets[k]];
        all = b.depth_normals && depth_normals_pipeline(b.program, b.prepass_variant, unpack_render_state(b.render_state).cull, prepass_wants_layers_, b.layout, b.flipped, prepass_wants_plane_).valid();
    }
    if (samples == 1) for (const OcclusionState::Draw& d : o.terrain) {
        const Bucket& b = buckets_[d.bucket];
        all = all && b.depth_normals && depth_normals_pipeline(b.program, b.prepass_variant, unpack_render_state(b.render_state).cull, prepass_wants_layers_, b.layout, b.flipped, prepass_wants_plane_).valid();
    }
    warming_ = warming;
    if (!all) return;
    if (samples > 1) {
        const OcclusionState::Camera& cam = o.cameras[o.camera];
        if (o.dn_auto && o.frames < cam.dn_paused_until) return;
        o.dn_own = true;
        occlusion_extra_entries_ += occlusion_entries_;
    }
    occlusion_dn_active_ = true;
}

// The shadow views drawn every frame test their casters against the receivers the camera reaches past its occluders: a caster farther from the
// light than every reached receiver over its footprint shades nothing the camera sees. A kept tile (the sun's and the local cache) holds every caster.
void Renderer::occlusion_shadow_plan(const RenderSettings& settings) {
    OcclusionState& o = *occlusion_;
    const core::ScopedZone zone("occlusion-shadow-plan", "renderer");
    o.shadow_tests.clear();
    o.shadow_table.clear();
    o.shadow_places.clear();
    o.shadow_of_test.clear();
    o.shadow_count = 0;
    o.shadow_entries = 0;
    o.shadow_auto = settings.occlusion_shadows == Occlusion::Auto;
    if (settings.occlusion_shadows == Occlusion::Off || !settings.shadows || shadow_views_.empty() || shadow_buckets_.empty() || !o.receivers_pipeline.valid()) return;
    // the fog's shafts and lamps read the shadows along whole view rays, past what the camera sees
    if (light_shafts_this_frame() || fog_lights_this_frame()) return;
    // a camera draw that shows what lies behind the occluders shades points no froxel holds; any program, as a custom one may read the shadows
    for (const Bucket& b : buckets_) if (!depth_hides(unpack_render_state(b.render_state))) return;
    const OcclusionState::Camera& cam = o.cameras[o.camera];
    if (o.shadow_auto && o.frames < cam.shadows_paused_until) { stats_.occlusion_shadows_paused = true; return; }
    occlusion_shadow_of_.assign(shadow_buckets_.size(), kRunNone);
    std::uint64_t total = 0;
    for (std::size_t vi = 0; vi < shadow_views_.size() && o.shadow_tests.size() < kOcclusionShadowViews; ++vi) {
        const ShadowView& v = shadow_views_[vi];
        const bool fresh = v.kind == 0 ? !settings.sun_shadow_cache && !sun_shadow_load_ : !settings.local_shadow_cache;
        if (!v.render || !fresh || v.layer != 0 || v.strip || v.layered || v.bucket_count == 0) continue;
        OcclusionState::ShadowTest t;
        t.view = static_cast<std::uint32_t>(vi);
        // a receiver's lookups reach this many of the view's texels past it: the soft filter's taps, or the penumbra's search and its taps
        const bool penumbra = penumbra_compiled() && settings.shadow_penumbra != ShadowPenumbraTier::Off && v.light < lights_.size() && lights_[v.light].light.soft_shadows;
        t.reach = std::max(penumbra ? 18.0f : 0.0f, v.reach + static_cast<float>(v.filter) + 1.5f);
        t.first = o.shadow_count;
        for (std::uint32_t bi = v.first_bucket; bi < v.first_bucket + v.bucket_count && bi < shadow_buckets_.size(); ++bi) {
            const Bucket& b = shadow_buckets_[bi];
            if (b.cull_key == kNone || b.procedural || b.draw_buffer.valid() || b.index_count != 0 || b.vegetation != kNone || b.count_args.valid() || b.program == kImpostorProgram) continue;
            const GpuMesh* mesh = meshes_->mesh(b.mesh);
            if (mesh == nullptr || b.lod >= mesh->lods.size()) continue;
            const std::uint64_t capacity = b.gpu_arg != kNone ? cull_->shadow.regions[b.cull_key].high : b.instance_count;
            if (capacity == 0) continue;
            occlusion_shadow_of_[bi] = o.shadow_count;
            o.shadow_of_test.push_back(bi);
            o.shadow_places.push_back(static_cast<std::uint32_t>(total));
            o.shadow_table.insert(o.shadow_table.end(), {0u, 0u, static_cast<std::uint32_t>(total), kBucketTested, mesh->lods[b.lod].index_count, b.first_index, b.base_vertex, 0u});
            total += capacity;
            ++o.shadow_count;
        }
        t.count = o.shadow_count - t.first;
        if (t.count != 0) o.shadow_tests.push_back(t);
    }
    if (o.shadow_count == 0 || total == 0) { occlusion_shadow_of_.assign(shadow_buckets_.size(), kRunNone); o.shadow_tests.clear(); return; }
    o.shadow_entries = total;
    occlusion_extra_entries_ += total;
    occlusion_shadows_active_ = true;
}

VegetationOcclusion Renderer::vegetation_occlusion() const noexcept {
    if (!occlusion_active_ || occlusion_->prepass_draws.empty()) return {};
    return {occlusion_->frame_words, occlusion_->pyramid.buffer};
}

void Renderer::occlusion_submit(rg::Graph& graph, std::uint32_t samples, r::BufferHandle materials) {
    if (!occlusion_active_) return;
    OcclusionState& o = *occlusion_;
    core::ZoneSequence part("occlusion-tables", "renderer");
    OcclusionState::Camera& cam = o.cameras[o.camera];
    const std::uint32_t nb = o.buckets;
    for (std::uint32_t k = 0; k < nb; ++k) {
        const Bucket& b = buckets_[o.camera_buckets[k]];
        o.table[k * kBucketWords] = instance_base(b);
        o.table[k * kBucketWords + 1] = b.gpu_arg != kNone ? (b.gpu_arg | kFromArgs) : b.instance_count;
    }
    cut_steps(o.walk, o.table, o.places, occlusion_entries_);
    if (occlusion_shadows_active_) cut_steps(o.shadow_walk, o.shadow_table, o.shadow_places, o.shadow_entries);
    // the history: one stamp per store slot, this frame's where phase B drew the slot; read from one buffer, written to the other
    const std::uint64_t slots = std::max<std::uint32_t>(transient_base_, 1u);
    if (!cam.history[0].valid() || cam.history_bytes < slots * 4 || cam.history_bytes > 16 * slots * 4 + 4096) {
        for (r::BufferHandle& h : cam.history) if (h.valid()) device_.destroy(h);
        cam.history_bytes = std::bit_ceil(std::max<std::uint64_t>(slots * 4, 256));
        for (r::BufferHandle& h : cam.history) {
            r::BufferDesc bd;
            bd.size = cam.history_bytes;
            bd.usage = r::BufferUsage::Storage | r::BufferUsage::CopyDest;
            bd.memory = r::MemoryKind::Device;
            bd.name = "occlusion-history";
            h = device_.create_buffer(bd);
        }
        cam.clear = true;
        o.cut = true;
        stats_.occlusion_cut = true;
    }
    const r::BufferHandle history_in = cam.history[cam.flip], history_out = cam.history[cam.flip ^ 1u];
    cam.flip ^= 1u;
    const std::uint32_t last = cam.stamp;
    cam.stamp = cam.stamp + 1 == 0 ? 1u : cam.stamp + 1;
    const DepthPyramidLayout layout = depth_pyramid_layout(o.width, o.height);
    const DepthPyramidInfo info = depth_pyramid_info(layout);
    std::vector<std::uint32_t> frame(kFWords, 0u);
    const Mat4 vp = raster_projection_ * frame_view_;  // the occluders' pyramid was drawn with this frame's jitter
    for (std::uint32_t i = 0; i < 16; ++i) frame[kFMatrix + i] = fbits(vp.m[i]);
    frame[kFWidth] = o.width;
    frame[kFHeight] = o.height;
    frame[kFFlags] = (o.cut ? kFlagCut : 0u) | (o.culled_list ? kFlagCulledList : 0u) | (camera_.camera.orthographic ? kFlagOrtho : 0u) | (camera_depth(device_).reversed ? kFlagReversed : 0u);
    frame[kFRecordStep] = store_record_step();
    frame[kFStamp] = cam.stamp;
    frame[kFLastStamp] = last;
    frame[kFMargin] = fbits(kDepthMargin);
    frame[kFOccluderPixels] = fbits(static_cast<float>(std::max(o.width, o.height)) * kOccluderShare);
    frame[kFHistory] = static_cast<std::uint32_t>(cam.history_bytes / 4);
    frame[kFListA] = static_cast<std::uint32_t>(occlusion_list_base_);
    frame[kFListB] = static_cast<std::uint32_t>(occlusion_list_base_ + occlusion_entries_);
    frame[kFListC] = static_cast<std::uint32_t>(occlusion_list_base_ + 2 * occlusion_entries_);
    frame[kFArgsB] = nb;
    frame[kFCounts] = nb * 3 * kArgWords;
    frame[kFNear] = fbits(camera_.camera.near_plane);
    frame[kFFar] = fbits(camera_.camera.far_plane);
    frame[kFMaxLevel] = kMaxDepthPyramidLevels - 1;
    {
        // each slice's near distance as the raster depth the pyramid holds
        const std::array<double, kOcclusionFroxelsZ + 1> d = froxel_slices(camera_.camera.near_plane, camera_.camera.far_plane, camera_.camera.orthographic);
        const D4 p = d4(raster_projection_);
        for (std::uint32_t k = 0; k <= kOcclusionFroxelsZ; ++k) {
            frame[kFSliceZ + k] = fbits(CameraDepth::at_distance(p, d[k]));
        }
    }
    std::memcpy(frame.data() + kFPyramid, &info, sizeof info);
    stats_.occlusion_pyramid_levels = layout.levels;
    const std::uint64_t args_bytes = (static_cast<std::uint64_t>(nb) * 3 * kArgWords + static_cast<std::uint64_t>(nb) * kCountWords) * 4;
    o.camera_args_bytes = args_bytes;
    frame[kFWork] = static_cast<std::uint32_t>(args_bytes / 4);
    o.frame = frame;
    if (nb) (void)make_buffer(device_, o.args, o.args_bytes, args_bytes + walk_bytes(o.walk.slots), r::BufferUsage::Storage | r::BufferUsage::Indirect | r::BufferUsage::CopySource, "occlusion-args");
    (void)make_buffer(device_, o.dummy, o.dummy_bytes, 256, r::BufferUsage::Storage, "occlusion-no-args");
    // draw runs on the occlusion lists: per camera run of tested draws one for phase B, of occluders one for phase A
    part.next("occlusion-runs");
    occlusion_runs_.assign(draw_runs_.size(), kRunNone);
    o.run_a_of.assign(draw_runs_.size(), kRunNone);
    o.runs_a.clear();
    o.runs_b.clear();
    std::vector<std::uint32_t> entries_a, entries_b;
    const auto add_run = [&](std::size_t i, std::uint32_t count, std::vector<std::uint32_t>& entries, std::vector<DrawRun>& runs, std::uint32_t arg_base, std::uint64_t list_base) {
        const auto at = static_cast<std::uint32_t>(runs.size());
        runs.push_back(DrawRun{static_cast<std::uint32_t>(entries.size() / cull::kRunEntryWords), count, at});
        for (std::uint32_t m = 0; m < count; ++m) {
            const Bucket& b = buckets_[i + m];
            const GpuLod& lod = meshes_->mesh(b.mesh)->lods[b.lod];
            const std::uint32_t k = occlusion_of_[i + m];
            entries.insert(entries.end(), {arg_base + k, static_cast<std::uint32_t>(lod.index_offset / lod.index_stride()), static_cast<std::uint32_t>(lod.vertex_offset / sizeof(GpuVertex)), static_cast<std::uint32_t>(list_base + o.places[k]), lod.page});
        }
        return at;
    };
    for (std::size_t i = 0; i < buckets_.size(); ++i) {
        const std::uint32_t run = run_of(camera_runs_, i);
        if (run >= kRunMember) continue;
        const std::uint32_t count = draw_runs_[run].count;
        bool tested = i + count <= buckets_.size(), occluders = tested;
        for (std::uint32_t m = 0; m < count && tested; ++m) {
            const std::uint32_t k = occlusion_of_[i + m];
            tested = k != kRunNone;
            occluders = occluders && tested && (o.table[k * kBucketWords + 3] & kBucketOccluder) != 0;
        }
        if (!tested) continue;
        occlusion_runs_[run] = add_run(i, count, entries_b, o.runs_b, nb, occlusion_list_base_ + occlusion_entries_);
        if (occluders) o.run_a_of[run] = add_run(i, count, entries_a, o.runs_a, 0u, occlusion_list_base_);
    }
    const auto table_of = [](const std::vector<DrawRun>& runs, const std::vector<std::uint32_t>& entries, std::vector<std::uint32_t>& t) {
        const auto n = static_cast<std::uint32_t>(runs.size()), records = static_cast<std::uint32_t>(entries.size() / cull::kRunEntryWords);
        t.assign({n, cull::kRunHeaderWords + n * cull::kRunWords, records, records * static_cast<std::uint32_t>(sizeof(r::DrawCountRecord))});
        for (const DrawRun& run : runs) t.insert(t.end(), {run.first, run.count});
        t.insert(t.end(), entries.begin(), entries.end());
    };
    table_of(o.runs_a, entries_a, o.keys_a);
    table_of(o.runs_b, entries_b, o.keys_b);
    o.ranges_a_at = static_cast<std::uint64_t>(o.keys_a[2]) * sizeof(r::DrawCountRecord);
    o.ranges_b_at = static_cast<std::uint64_t>(o.keys_b[2]) * sizeof(r::DrawCountRecord);
    (void)make_buffer(device_, o.draws_a, o.draws_a_bytes, o.ranges_a_at + std::max<std::size_t>(o.runs_a.size(), 1) * sizeof(r::DrawCountRange), r::BufferUsage::Storage | r::BufferUsage::Indirect, "occlusion-draws-a");
    (void)make_buffer(device_, o.draws_b, o.draws_b_bytes, o.ranges_b_at + std::max<std::size_t>(o.runs_b.size(), 1) * sizeof(r::DrawCountRange), r::BufferUsage::Storage | r::BufferUsage::Indirect, "occlusion-draws-b");
    // the prepass's commands in the forward pass's order: a run of occluders as one, else one per occluder draw
    std::size_t opaque_end = buckets_.size();
    for (std::size_t i = 0; i < buckets_.size(); ++i) if (buckets_[i].transparent) { opaque_end = i; break; }
    const bool warming = warming_;
    warming_ = true;
    o.prepass_draws.clear();
    for (std::size_t i = 0; i < opaque_end;) {
        const std::uint32_t run = run_of(camera_runs_, i), k = occlusion_of_[i];
        if (run < kRunMember && o.run_a_of[run] != kRunNone && i + draw_runs_[run].count <= opaque_end) {
            o.prepass_draws.push_back({static_cast<std::uint32_t>(i), k, o.run_a_of[run], occlusion_pipeline(buckets_[i], samples, false)});
            i += draw_runs_[run].count;
            continue;
        }
        if (k != kRunNone && (o.table[k * kBucketWords + 3] & kBucketOccluder) != 0) o.prepass_draws.push_back({static_cast<std::uint32_t>(i), k, kNone, occlusion_pipeline(buckets_[i], samples, false)});
        ++i;
    }
    o.dn_prepass.clear();
    if (o.dn_own) for (const OcclusionState::Draw& d : o.prepass_draws) o.dn_prepass.push_back(occlusion_pipeline(buckets_[d.bucket], 1, false));
    // At several samples the separate pixel-centre test keeps its own mesh occluders.
    o.prepass_draws.insert(o.prepass_draws.end(), o.terrain.begin(), o.terrain.end());
    stats_.occlusion_prepass_draws = static_cast<std::uint32_t>(o.prepass_draws.size());
    o.culled_draws.clear();
    if (o.culled_list)
        for (std::uint32_t k = 0; k < nb; ++k)
            if ((o.table[k * kBucketWords + 3] & kBucketTested) != 0) o.culled_draws.push_back({o.camera_buckets[k], k, kNone, occlusion_pipeline(buckets_[o.camera_buckets[k]], 1, true)});
    warming_ = warming;
    part.next("occlusion-passes");
    o.frame_words = frame_buffer(bytes_of(frame), r::BufferUsage::Storage, "occlusion-frame");
    const r::BufferHandle table = nb ? frame_buffer(bytes_of(o.table), r::BufferUsage::Storage, "occlusion-buckets") : o.dummy;
    const r::BufferHandle keys_a = frame_buffer(bytes_of(o.keys_a), r::BufferUsage::Storage, "occlusion-runs-a");
    const r::BufferHandle keys_b = frame_buffer(bytes_of(o.keys_b), r::BufferUsage::Storage, "occlusion-runs-b");
    r::BufferHandle zeros;
    if (nb && cam.clear) zeros = frame_buffer(std::vector<std::uint8_t>(static_cast<std::size_t>(cam.history_bytes), 0), r::BufferUsage::CopySource, "occlusion-history-clear");
    cam.clear = nb == 0;
    const r::BufferHandle source = cull_args().valid() ? cull_args() : o.dummy;
    const KernelBindings ba{o.frame_words, table, source, store_buffer_, o.args, history_in, history_out, keys_a, o.draws_a, {}, {}, true};
    const KernelBindings bb{o.frame_words, table, source, store_buffer_, o.args, history_in, history_out, keys_b, o.draws_b, {}, {}, true};
    const auto runs_a = static_cast<std::uint32_t>(o.runs_a.size()), runs_b = static_cast<std::uint32_t>(o.runs_b.size());
    // 1. phase A: the occluders' lists, arguments and runs
    if (nb) {
        rg::PassDesc p;
        p.name = "occlusion-select";
        p.queue = r::QueueType::Graphics;
        p.side_effects = true;
        const std::array<r::BufferHandle, 2> history = cam.history;
        const std::uint64_t history_bytes = cam.history_bytes;
        p.prologue = [zeros, history, history_bytes](rg::PassContext& ctx) {
            if (!zeros.valid()) return;
            const r::BufferBarrier to_copy[] = {{history[0], r::ResourceState::Common, r::ResourceState::CopyDest}, {history[1], r::ResourceState::Common, r::ResourceState::CopyDest}};
            ctx.list.barrier({}, to_copy);
            for (const r::BufferHandle h : history) ctx.list.copy_buffer(zeros, 0, h, 0, history_bytes);
            const r::BufferBarrier back[] = {{history[0], r::ResourceState::CopyDest, r::ResourceState::Common}, {history[1], r::ResourceState::CopyDest, r::ResourceState::Common}};
            ctx.list.barrier({}, back);
        };
        p.execute = [this, ba, runs_a](rg::PassContext& ctx) {
            const OcclusionState& os = *occlusion_;
            list_barriers(ctx.list, ba, true, false);
            os.run_steps(ctx.list, kSelect, os.walk, 0, os.walk.groups(), ba);
            os.place(ctx.list, os.walk, false, ba);
            os.run_draws(ctx.list, runs_a, ba);
            list_barriers(ctx.list, ba, false, true);
        };
        (void)graph.add_pass(std::move(p));
    }
    // 2. the occlusion prepass at the forward pass's sample count: the samples' own depth resolved to the farthest, or per sample a bound of it
    const bool resolves = occlusion_resolves(samples);
    r::TextureDesc cd;
    cd.width = o.width;
    cd.height = o.height;
    cd.format = r::Format::R32Float;
    cd.samples = samples;
    cd.usage = r::TextureUsage::RenderTarget | r::TextureUsage::Sampled | r::TextureUsage::Bindless;
    cd.name = "occlusion-depth";
    r::TextureDesc zd = cd;
    if (resolves) {
        cd.format = r::Format::D32Float;
        cd.samples = 1;
        cd.usage = r::TextureUsage::DepthStencil | r::TextureUsage::Sampled | r::TextureUsage::Bindless;
    }
    const rg::TextureId occluder_depth = graph.create_texture(cd);
    zd.format = r::Format::D32Float;
    zd.usage = r::TextureUsage::DepthStencil;
    zd.name = "occlusion-zbuffer";
    const rg::TextureId zbuffer = graph.create_texture(zd);
    const bool keeps_depth = std::any_of(features_.begin(), features_.end(), [](const std::unique_ptr<RendererFeature>& f) { return f->in_picture() && f->requires_occlusion_depth(); });
    if (keeps_depth) occlusion_zbuffer_ = zbuffer;
    {
        rg::PassDesc p;
        p.name = "occlusion-prepass";
        rg::PassAttachment a;
        a.texture = occluder_depth;
        a.load = r::LoadOp::Clear;
        a.store = r::StoreOp::Store;
        a.clear[0] = a.clear[1] = a.clear[2] = a.clear[3] = camera_depth(device_).clear();
        if (resolves) { p.depth.resolve = occluder_depth; p.depth.resolve_mode = camera_depth(device_).farthest(); }
        else p.colors = {a};
        p.depth.texture = zbuffer;
        p.depth.clear_depth = camera_depth(device_).clear();
        p.depth.load = r::LoadOp::Clear;
        p.depth.store = keeps_depth ? r::StoreOp::Store : r::StoreOp::DontCare;
        p.execute = [this, materials](rg::PassContext& ctx) {
            const OcclusionState& os = *occlusion_;
            ctx.list.set_viewport(r::Viewport{0, 0, static_cast<float>(os.width), static_cast<float>(os.height), 0, 1});
            ctx.list.set_scissor(r::Rect{0, 0, os.width, os.height});
            r::PipelineHandle bound;
            std::uint32_t bound_material = kNone;
            BindlessWindowTracker windows(ctx.list, &window_switches_);
            for (const OcclusionState::Draw& d : os.prepass_draws) {
                if (!d.pipeline.valid()) continue;
                const Bucket& b = buckets_[d.bucket];
                windows.use(b.window);
                if (d.pipeline != bound) {
                    ctx.list.set_pipeline(d.pipeline);
                    bind_material_program(ctx.list, b.program, b.variant & ~static_cast<std::uint32_t>(kLitDebug), MaterialPass::Occlusion, materials);
                    bound = d.pipeline;
                    bound_material = kNone;
                }
                if (b.material != bound_material) { bind_material_record(ctx.list, b.program, b.variant & ~static_cast<std::uint32_t>(kLitDebug), MaterialPass::Occlusion, b.material); bound_material = b.material; }
                const GpuLod& lod = meshes_->mesh(b.mesh)->lods[b.lod];
                if (d.run != kNone) bind_run_streams(ctx.list, b);
                else bind_mesh_streams(ctx.list, b, lod);
                if (d.k == kNone) bind_draw_buffer(ctx.list, b, MaterialPass::Occlusion);
                const std::uint32_t base = d.k == kNone ? instance_base(b) : d.run != kNone ? 0u : static_cast<std::uint32_t>(occlusion_list_base_ + os.places[d.k]);
                const GpuDrawPush push{base, kNone, 0, 0, MaterialStore::gpu_index(b.material), kNone, kNone, 0, b.draw_base, b.draw_stride, graph_instance_base_};
                ctx.list.push_constants(push_bytes(push));
                if (d.k == kNone) {
                    ctx.list.draw_indexed(b.index_count, b.instance_count, b.first_index, static_cast<std::int32_t>(b.base_vertex), 0);
                } else if (d.run != kNone) {
                    const DrawRun& run = os.runs_a[d.run];
                    run_commands_.fetch_add(1, std::memory_order_relaxed);
                    ctx.list.draw_indexed_indirect_count(os.draws_a, run.first, os.draws_a, os.ranges_a_at + static_cast<std::uint64_t>(run.range) * sizeof(r::DrawCountRange), run.count);
                } else {
                    ctx.list.draw_indexed_indirect(os.args, static_cast<std::uint64_t>(d.k) * kArgWords * 4, 1, kArgWords * 4);
                }
            }
        };
        (void)graph.add_pass(std::move(p));
    }
    // 3. the pyramid of the occluders' samples
    o.pyramid = add_depth_pyramid(graph, occluder_depth, o.width, o.height, resolves ? 1u : samples);
    if (!o.pyramid.valid()) {
        // without a pyramid (its kernels failed) the forward pass draws the lists it would have drawn
        occlusion_active_ = false;
        occlusion_dn_active_ = occlusion_shadows_active_ = false;
        stats_.occlusion = stats_.occlusion_shadows = false;
        occlusion_of_.assign(buckets_.size(), kRunNone);
        occlusion_runs_.assign(draw_runs_.size(), kRunNone);
        occlusion_shadow_of_.assign(shadow_buckets_.size(), kRunNone);
        return;
    }
    if (!nb) {
        // The forced control draws the pyramid without a block test to read it.
        if (vegetation_source_ && !vegetation_source_->feedback().active) graph.export_resource(o.pyramid.buffer, r::ResourceState::ShaderRead);
        cam.submitted = kNone;
        return;
    }
    // 4. phase B: every tested entry against the pyramid, the drawn ones' lists and runs, the counts into this frame's ring slot
    OcclusionLate& lt = cam.late[frame_ % cam.late.size()];
    // a slot whose read-back is still open is not written: this frame's counts are not read
    const auto done = std::make_shared<std::atomic<bool>>(false);
    r::BufferHandle late_buffer;
    if (!lt.read.open(device_)) {
        lt.read.clear();
        lt.dn_own = o.dn_own;
        lt.dn_active = false;
        lt.dn_at = args_bytes;
        lt.shadow_at = lt.dn_at + (o.dn_own ? static_cast<std::uint64_t>(nb) * kCountWords * 4 : 0u);
        lt.froxels_at = lt.shadow_at + (occlusion_shadows_active_ ? static_cast<std::uint64_t>(o.shadow_count) * kCountWords * 4 : 0u);
        const std::uint64_t late_bytes = lt.froxels_at + (occlusion_shadows_active_ ? static_cast<std::uint64_t>(kFroxels) * 4 : 0u);
        lt.shadow_indices.clear();
        if (occlusion_shadows_active_) for (std::uint32_t k = 0; k < o.shadow_count; ++k) lt.shadow_indices.push_back(o.shadow_table[k * kBucketWords + 4]);
        lt.dn_done = o.dn_own ? std::make_shared<std::atomic<bool>>(false) : nullptr;
        lt.shadow_done = occlusion_shadows_active_ ? std::make_shared<std::atomic<bool>>(false) : nullptr;
        if (!lt.buffer.valid() || lt.bytes < late_bytes) {
            if (lt.buffer.valid()) device_.destroy(lt.buffer);
            lt.bytes = std::bit_ceil(std::max<std::uint64_t>(late_bytes, 256));
            r::BufferDesc rb;
            rb.size = lt.bytes;
            rb.memory = r::MemoryKind::Readback;
            rb.usage = r::BufferUsage::CopyDest;
            rb.name = "occlusion-counts";
            lt.buffer = device_.create_buffer(rb);
        }
        lt.buckets.resize(nb);
        for (std::uint32_t k = 0; k < nb; ++k) lt.buckets[k] = {o.table[k * kBucketWords + 4], o.table[k * kBucketWords + 3]};
        lt.pending = true;
        cam.submitted = static_cast<std::uint32_t>(frame_ % cam.late.size());
        lt.done = done;
        late_buffer = lt.buffer;
    } else {
        cam.submitted = kNone;
    }
    rg::PassDesc p;
    p.name = "occlusion-test";
    p.queue = r::QueueType::Graphics;
    p.side_effects = true;
    p.reads = {rg::ResourceUse{o.pyramid.buffer, rg::Access::ShaderRead}};
    const rg::BufferId pyramid_id = o.pyramid.buffer;
    p.execute = [this, bb, runs_b, pyramid_id](rg::PassContext& ctx) {
        const OcclusionState& os = *occlusion_;
        KernelBindings b = bb;
        b.pyramid = ctx.buffer(pyramid_id);
        list_barriers(ctx.list, b, true, false);
        os.run_steps(ctx.list, kTest, os.walk, 0, os.walk.groups(), b);
        os.place(ctx.list, os.walk, true, b);
        os.run_draws(ctx.list, runs_b, b);
        list_barriers(ctx.list, b, false, true);
    };
    p.epilogue = [bb, late_buffer, args_bytes, done](rg::PassContext& ctx) {
        done->store(true, std::memory_order_release);
        if (!late_buffer.valid()) return;
        const r::BufferBarrier to_copy[] = {{bb.args, r::ResourceState::IndirectArgument, r::ResourceState::CopySource}};
        ctx.list.barrier({}, to_copy);
        ctx.list.copy_buffer(bb.args, 0, late_buffer, 0, args_bytes);
        const r::BufferBarrier back[] = {{bb.args, r::ResourceState::CopySource, r::ResourceState::IndirectArgument}};
        ctx.list.barrier({}, back);
    };
    (void)graph.add_pass(std::move(p));
    occlusion_shadow_submit(graph);
}

// The shadow views' test: the froxels the camera reaches, their rectangles in each tested view's tile of the receivers' atlas, its pyramid,
// and per view csTest of its casters against its tile; the survivors' lists and runs are what the shadow passes draw.
void Renderer::occlusion_shadow_submit(rg::Graph& graph) {
    if (!occlusion_active_ || !occlusion_shadows_active_) return;
    OcclusionState& o = *occlusion_;
    core::ZoneSequence part("occlusion-shadow-tables", "renderer");
    const std::uint32_t ns = o.shadow_count;
    for (std::uint32_t k = 0; k < ns; ++k) {
        const Bucket& b = shadow_buckets_[o.shadow_of_test[k]];
        o.shadow_table[k * kBucketWords] = instance_base(b);
        o.shadow_table[k * kBucketWords + 1] = b.gpu_arg != kNone ? (b.gpu_arg | kFromArgs) : b.instance_count;
    }
    const std::uint64_t list_base = occlusion_list_base_ + o.shadow_list_base;
    // the receivers' words: the camera's view-space solve of a window corner at a distance, the slices, per view its composition and pads
    const auto tests = static_cast<std::uint32_t>(o.shadow_tests.size());
    std::vector<std::uint32_t> words(kRViews + kRViewWords * tests, 0u);
    {
        const D4 p = d4(raster_projection_);
        const double a00 = p.at(0, 0), a01 = p.at(0, 1), a10 = p.at(1, 0), a11 = p.at(1, 1), det = a00 * a11 - a01 * a10;
        const double inv[4] = {det != 0 ? a11 / det : 0.0, det != 0 ? -a01 / det : 0.0, det != 0 ? -a10 / det : 0.0, det != 0 ? a00 / det : 0.0};
        const double solve[10] = {p.at(0, 2), p.at(0, 3), p.at(1, 2), p.at(1, 3), p.at(3, 2), p.at(3, 3), inv[0], inv[1], inv[2], inv[3]};
        for (std::uint32_t i = 0; i < 10; ++i) words[kRSolve + i] = fbits(static_cast<float>(solve[i]));
        const std::array<double, kOcclusionFroxelsZ + 1> d = froxel_slices(camera_.camera.near_plane, camera_.camera.far_plane, camera_.camera.orthographic);
        for (std::uint32_t k = 0; k <= kOcclusionFroxelsZ; ++k) {
            words[kRSlices + k] = fbits(static_cast<float>(d[k]));
            words[kRSliceZ + k] = fbits(CameraDepth::at_distance(p, d[k]));
        }
        // one camera pixel in the window, which a reference frame's offset moves the froxels by at most
        words[kRPixel] = fbits(2.0f / static_cast<float>(std::max(o.width, 1u)));
        words[kRPixel + 1] = fbits(2.0f / static_cast<float>(std::max(o.height, 1u)));
    }
    const D4 camera_world = inverse(d4(frame_view_));
    const DepthPyramidLayout layout = depth_pyramid_layout(kReceiverAtlas, kReceiverAtlas);
    const DepthPyramidInfo info = depth_pyramid_info(layout);
    // the atlas format's rounding of a stored depth below the caster's raster depth
    const float margin = shadow_atlas_format() == r::Format::R16Float ? 1.0f / 1024.0f : kDepthMargin;
    std::vector<std::vector<std::uint32_t>> frames(tests);
    for (std::uint32_t ti = 0; ti < tests; ++ti) {
        const OcclusionState::ShadowTest& t = o.shadow_tests[ti];
        const ShadowView& v = shadow_views_[t.view];
        const std::uint32_t tile_x = (ti % 4) * kOcclusionReceiverTile, tile_y = (ti / 4) * kOcclusionReceiverTile;
        D4 anchor;
        anchor.at(0, 3) = -static_cast<double>(v.sphere_centre.x); anchor.at(1, 3) = -static_cast<double>(v.sphere_centre.y); anchor.at(2, 3) = -static_cast<double>(v.sphere_centre.z);
        const D4 light = d4(v.view_projection);
        const D4 compose = light * anchor * camera_world;
        std::uint32_t* w = words.data() + kRViews + ti * kRViewWords;
        for (std::uint32_t i = 0; i < 16; ++i) w[kVMatrix + i] = fbits(static_cast<float>(compose.m[i]));
        for (int row = 0; row < 4; ++row) w[kVForward + static_cast<std::uint32_t>(row)] = fbits(static_cast<float>(light.at(row, 0) * static_cast<double>(v.forward.x) + light.at(row, 1) * static_cast<double>(v.forward.y) + light.at(row, 2) * static_cast<double>(v.forward.z)));
        const float reach = t.reach;
        w[kVTileX] = fbits(static_cast<float>(tile_x));
        w[kVTileY] = fbits(static_cast<float>(tile_y));
        w[kVPad] = fbits(std::ceil(reach * static_cast<float>(kOcclusionReceiverTile) / static_cast<float>(std::max(v.size, 1u))) + 1.0f);
        // a receiver's plane holds at most eight texels of depth per texel across the reach (lighting.slang shadow_view's `keep`)
        w[kVDepthPad] = fbits(12.0f * (reach + 2.0f) * v.texel_world);
        w[kVTile] = fbits(static_cast<float>(kOcclusionReceiverTile));
        w[kVAtlas] = fbits(static_cast<float>(kReceiverAtlas));
        std::vector<std::uint32_t>& f = frames[ti];
        f.assign(kFWords, 0u);
        for (std::uint32_t i = 0; i < 16; ++i) f[kFMatrix + i] = fbits(v.view_projection.m[i]);
        f[kFWidth] = f[kFHeight] = kOcclusionReceiverTile;
        f[kFRecordStep] = store_record_step();
        f[kFMargin] = fbits(margin);
        f[kFListB] = static_cast<std::uint32_t>(list_base);
        f[kFArgsB] = ns;
        f[kFCounts] = ns * 3 * kArgWords;
        f[kFWork] = ns * (3 * kArgWords + kCountWords);
        f[kFOrigin] = fbits(v.sphere_centre.x); f[kFOrigin + 1] = fbits(v.sphere_centre.y); f[kFOrigin + 2] = fbits(v.sphere_centre.z);
        f[kFTileX] = tile_x;
        f[kFTileY] = tile_y;
        f[kFMaxLevel] = kReceiverMaxLevel;
        std::memcpy(f.data() + kFPyramid, &info, sizeof info);
    }
    (void)make_buffer(device_, o.froxels, o.froxels_bytes, static_cast<std::uint64_t>(kFroxels) * 4, r::BufferUsage::Storage | r::BufferUsage::CopySource, "occlusion-froxels");
    const std::uint64_t args_bytes = (static_cast<std::uint64_t>(ns) * 3 * kArgWords + static_cast<std::uint64_t>(ns) * kCountWords) * 4;
    (void)make_buffer(device_, o.shadow_args, o.shadow_args_bytes, args_bytes + walk_bytes(o.shadow_walk.slots), r::BufferUsage::Storage | r::BufferUsage::Indirect | r::BufferUsage::CopySource, "occlusion-shadow-args");
    // the shadow buckets' runs whose members are all tested: one occlusion run each
    occlusion_shadow_runs_.assign(draw_runs_.size(), kRunNone);
    o.shadow_runs.clear();
    std::vector<std::uint32_t> entries;
    for (const OcclusionState::ShadowTest& t : o.shadow_tests) {
        const ShadowView& v = shadow_views_[t.view];
        const std::uint32_t end = v.first_bucket + v.bucket_count;
        for (std::uint32_t bi = v.first_bucket; bi < end; ++bi) {
            const std::uint32_t run = run_of(shadow_runs_, bi);
            if (run >= kRunMember || bi + draw_runs_[run].count > end) continue;
            const std::uint32_t count = draw_runs_[run].count;
            bool tested = true;
            for (std::uint32_t m = 0; m < count && tested; ++m) tested = occlusion_shadow_of_[bi + m] != kRunNone;
            if (!tested) continue;
            const auto at = static_cast<std::uint32_t>(o.shadow_runs.size());
            o.shadow_runs.push_back(DrawRun{static_cast<std::uint32_t>(entries.size() / cull::kRunEntryWords), count, at});
            for (std::uint32_t m = 0; m < count; ++m) {
                const Bucket& b = shadow_buckets_[bi + m];
                const GpuLod& lod = meshes_->mesh(b.mesh)->lods[b.lod];
                const std::uint32_t k = occlusion_shadow_of_[bi + m];
                entries.insert(entries.end(), {ns + k, static_cast<std::uint32_t>(lod.index_offset / lod.index_stride()), static_cast<std::uint32_t>(lod.vertex_offset / sizeof(GpuVertex)), static_cast<std::uint32_t>(list_base + o.shadow_places[k]), lod.page});
            }
            occlusion_shadow_runs_[run] = at;
        }
    }
    {
        const auto n = static_cast<std::uint32_t>(o.shadow_runs.size()), records = static_cast<std::uint32_t>(entries.size() / cull::kRunEntryWords);
        o.shadow_keys.assign({n, cull::kRunHeaderWords + n * cull::kRunWords, records, records * static_cast<std::uint32_t>(sizeof(r::DrawCountRecord))});
        for (const DrawRun& run : o.shadow_runs) o.shadow_keys.insert(o.shadow_keys.end(), {run.first, run.count});
        o.shadow_keys.insert(o.shadow_keys.end(), entries.begin(), entries.end());
        o.shadow_ranges_at = static_cast<std::uint64_t>(records) * sizeof(r::DrawCountRecord);
    }
    (void)make_buffer(device_, o.shadow_draws, o.shadow_draws_bytes, o.shadow_ranges_at + std::max<std::size_t>(o.shadow_runs.size(), 1) * sizeof(r::DrawCountRange), r::BufferUsage::Storage | r::BufferUsage::Indirect, "occlusion-shadow-draws");
    part.next("occlusion-shadow-passes");
    const r::BufferHandle receiver_words = frame_buffer(bytes_of(words), r::BufferUsage::Storage, "occlusion-receivers");
    const r::BufferHandle table = frame_buffer(bytes_of(o.shadow_table), r::BufferUsage::Storage, "occlusion-shadow-buckets");
    const r::BufferHandle keys = frame_buffer(bytes_of(o.shadow_keys), r::BufferUsage::Storage, "occlusion-shadow-runs");
    std::vector<r::BufferHandle> frame_words(tests);
    for (std::uint32_t ti = 0; ti < tests; ++ti) frame_words[ti] = frame_buffer(bytes_of(frames[ti]), r::BufferUsage::Storage, "occlusion-shadow-frame");
    const r::BufferHandle source = cull_args().valid() ? cull_args() : o.dummy;
    // 1. the froxels the camera reaches past its occluders
    {
        rg::PassDesc p;
        p.name = "occlusion-froxels";
        p.queue = r::QueueType::Graphics;
        p.side_effects = true;
        p.reads = {rg::ResourceUse{o.pyramid.buffer, rg::Access::ShaderRead}};
        const rg::BufferId pyramid_id = o.pyramid.buffer;
        KernelBindings bind;
        bind.frame = o.frame_words;
        bind.froxels = o.froxels;
        p.execute = [this, bind, pyramid_id](rg::PassContext& ctx) {
            const OcclusionState& os = *occlusion_;
            KernelBindings b = bind;
            b.pyramid = ctx.buffer(pyramid_id);
            const r::BufferBarrier begin[] = {{b.froxels, r::ResourceState::Common, r::ResourceState::ShaderWrite}};
            ctx.list.barrier({}, begin);
            os.bind(ctx.list, kFroxelsKernel, b);
            ctx.list.dispatch((kFroxels + 127) / 128, 1, 1);
            const r::BufferBarrier end[] = {{b.froxels, r::ResourceState::ShaderWrite, r::ResourceState::Common}};
            ctx.list.barrier({}, end);
        };
        (void)graph.add_pass(std::move(p));
    }
    // 2. per tested view and reached froxel its rectangle at its farthest light depth: each texel keeps the farthest receiver over it
    r::TextureDesc rd;
    rd.width = rd.height = kReceiverAtlas;
    rd.format = r::Format::R32Float;
    rd.usage = r::TextureUsage::RenderTarget | r::TextureUsage::Sampled | r::TextureUsage::Bindless;
    rd.name = "occlusion-receivers";
    const rg::TextureId receivers = graph.create_texture(rd);
    r::TextureDesc zd = rd;
    zd.format = r::Format::D32Float;
    zd.usage = r::TextureUsage::DepthStencil;
    zd.name = "occlusion-receivers-depth";
    const rg::TextureId receivers_depth = graph.create_texture(zd);
    {
        rg::PassDesc p;
        p.name = "occlusion-receivers";
        rg::PassAttachment a;
        a.texture = receivers;
        a.load = r::LoadOp::Clear;
        a.store = r::StoreOp::Store;
        a.clear[0] = a.clear[1] = a.clear[2] = a.clear[3] = 0;
        p.colors = {a};
        p.depth.texture = receivers_depth;
        p.depth.load = r::LoadOp::Clear;
        p.depth.store = r::StoreOp::DontCare;
        p.depth.clear_depth = 0;
        const r::BufferHandle froxels = o.froxels;
        p.execute = [this, receiver_words, froxels, tests](rg::PassContext& ctx) {
            const OcclusionState& os = *occlusion_;
            ctx.list.set_viewport(r::Viewport{0, 0, static_cast<float>(kReceiverAtlas), static_cast<float>(kReceiverAtlas), 0, 1});
            ctx.list.set_scissor(r::Rect{0, 0, kReceiverAtlas, kReceiverAtlas});
            ctx.list.set_pipeline(os.receivers_pipeline);
            ctx.list.set_parameter_buffer(r::BindingKind::StorageBuffer, os.receivers_froxels_slot, froxels, 0);
            ctx.list.set_parameter_buffer(r::BindingKind::StorageBuffer, os.receivers_words_slot, receiver_words, 0);
            ctx.list.draw(6, kFroxels / kOcclusionFroxelChunk * tests, 0, 0);
        };
        (void)graph.add_pass(std::move(p));
    }
    // 3. the atlas's pyramid: a level up to the tile's side never spans two tiles
    const DepthPyramid pyramid = add_depth_pyramid(graph, receivers, kReceiverAtlas, kReceiverAtlas);
    if (!pyramid.valid()) {
        occlusion_shadows_active_ = false;
        stats_.occlusion_shadows = false;
        occlusion_shadow_of_.assign(shadow_buckets_.size(), kRunNone);
        occlusion_shadow_runs_.assign(draw_runs_.size(), kRunNone);
        return;
    }
    // 4. per view its casters against its tile; the counts and the froxels' marks into the frame's ring slot
    OcclusionState::Camera& cam = o.cameras[o.camera];
    const OcclusionLate& lt = cam.late[frame_ % cam.late.size()];
    rg::PassDesc p;
    p.name = "occlusion-shadow-test";
    p.queue = r::QueueType::Graphics;
    p.side_effects = true;
    p.reads = {rg::ResourceUse{pyramid.buffer, rg::Access::ShaderRead}};
    const rg::BufferId pyramid_id = pyramid.buffer;
    const KernelBindings bind{{}, table, source, store_buffer_, o.shadow_args, o.dummy, o.dummy, keys, o.shadow_draws};
    const auto runs = static_cast<std::uint32_t>(o.shadow_runs.size());
    p.execute = [this, bind, frame_words, runs, pyramid_id](rg::PassContext& ctx) {
        const OcclusionState& os = *occlusion_;
        KernelBindings b = bind;
        b.pyramid = ctx.buffer(pyramid_id);
        list_barriers(ctx.list, b, true, false);
        for (std::size_t ti = 0; ti < frame_words.size(); ++ti) {
            const OcclusionState::ShadowTest& t = os.shadow_tests[ti];
            const std::uint32_t first = os.shadow_walk.first[t.first];
            b.frame = frame_words[ti];
            os.run_steps(ctx.list, kTest, os.shadow_walk, first, os.shadow_walk.first[t.first + t.count] - first, b);
        }
        // the lists' places and the counts' are the same in every view's words
        b.frame = frame_words.empty() ? r::BufferHandle{} : frame_words[0];
        os.place(ctx.list, os.shadow_walk, true, b);
        os.run_draws(ctx.list, runs, b);
        list_barriers(ctx.list, b, false, true);
    };
    const r::BufferHandle late_buffer = lt.buffer, args = o.shadow_args, froxels = o.froxels;
    const std::uint64_t counts_at = static_cast<std::uint64_t>(ns) * 3 * kArgWords * 4, counts_bytes = static_cast<std::uint64_t>(ns) * kCountWords * 4;
    const std::uint64_t shadow_at = lt.shadow_at, froxels_at = lt.froxels_at;
    if (cam.submitted != kNone) p.epilogue = [args, froxels, late_buffer, counts_at, counts_bytes, shadow_at, froxels_at, done = lt.shadow_done](rg::PassContext& ctx) {
        const r::BufferBarrier to_copy[] = {{args, r::ResourceState::IndirectArgument, r::ResourceState::CopySource}, {froxels, r::ResourceState::Common, r::ResourceState::CopySource}};
        ctx.list.barrier({}, to_copy);
        ctx.list.copy_buffer(args, counts_at, late_buffer, shadow_at, counts_bytes);
        ctx.list.copy_buffer(froxels, 0, late_buffer, froxels_at, static_cast<std::uint64_t>(kFroxels) * 4);
        const r::BufferBarrier back[] = {{args, r::ResourceState::CopySource, r::ResourceState::IndirectArgument}, {froxels, r::ResourceState::CopySource, r::ResourceState::Common}};
        ctx.list.barrier({}, back);
        if (done) done->store(true, std::memory_order_release);
    };
    (void)graph.add_pass(std::move(p));
}

// The depth-normals prepass's own test where the forward pass multisamples: phase A's draws at one sample into a target of its own, its pyramid,
// csTest of every tested draw against it; the prepass draws those lists.
void Renderer::occlusion_depth_normals_submit(rg::Graph& graph, r::BufferHandle materials) {
    if (!occlusion_active_ || !occlusion_dn_active_) return;
    OcclusionState& o = *occlusion_;
    OcclusionState::Camera& cam = o.cameras[o.camera];
    OcclusionLate& lt = cam.late[frame_ % cam.late.size()];
    if (cam.submitted != kNone) lt.dn_active = true;
    if (!o.dn_own) return;
    core::ZoneSequence part("occlusion-dn-tables", "renderer");
    const std::uint32_t nb = o.buckets;
    const std::uint64_t list_base = occlusion_list_base_ + o.dn_list_base;
    std::vector<std::uint32_t> frame = o.frame;
    frame[kFListB] = static_cast<std::uint32_t>(list_base);
    frame[kFHistory] = 0;  // no stamps: phase A follows the forward pass's draws
    frame[kFFlags] &= ~kFlagCulledList;
    const std::uint64_t args_bytes = o.camera_args_bytes;
    (void)make_buffer(device_, o.dn_args, o.dn_args_bytes, args_bytes + walk_bytes(o.walk.slots), r::BufferUsage::Storage | r::BufferUsage::Indirect | r::BufferUsage::CopySource, "occlusion-dn-args");
    occlusion_dn_runs_.assign(draw_runs_.size(), kRunNone);
    o.dn_runs.clear();
    std::vector<std::uint32_t> entries;
    for (std::size_t i = 0; i < buckets_.size(); ++i) {
        const std::uint32_t run = run_of(camera_runs_, i);
        if (run >= kRunMember || occlusion_runs_.size() <= run || occlusion_runs_[run] == kRunNone) continue;
        const std::uint32_t count = draw_runs_[run].count;
        const auto at = static_cast<std::uint32_t>(o.dn_runs.size());
        o.dn_runs.push_back(DrawRun{static_cast<std::uint32_t>(entries.size() / cull::kRunEntryWords), count, at});
        for (std::uint32_t m = 0; m < count; ++m) {
            const Bucket& b = buckets_[i + m];
            const GpuLod& lod = meshes_->mesh(b.mesh)->lods[b.lod];
            const std::uint32_t k = occlusion_of_[i + m];
            entries.insert(entries.end(), {nb + k, static_cast<std::uint32_t>(lod.index_offset / lod.index_stride()), static_cast<std::uint32_t>(lod.vertex_offset / sizeof(GpuVertex)), static_cast<std::uint32_t>(list_base + o.places[k]), lod.page});
        }
        occlusion_dn_runs_[run] = at;
    }
    {
        const auto n = static_cast<std::uint32_t>(o.dn_runs.size()), records = static_cast<std::uint32_t>(entries.size() / cull::kRunEntryWords);
        o.dn_keys.assign({n, cull::kRunHeaderWords + n * cull::kRunWords, records, records * static_cast<std::uint32_t>(sizeof(r::DrawCountRecord))});
        for (const DrawRun& run : o.dn_runs) o.dn_keys.insert(o.dn_keys.end(), {run.first, run.count});
        o.dn_keys.insert(o.dn_keys.end(), entries.begin(), entries.end());
        o.dn_ranges_at = static_cast<std::uint64_t>(records) * sizeof(r::DrawCountRecord);
    }
    (void)make_buffer(device_, o.dn_draws, o.dn_draws_bytes, o.dn_ranges_at + std::max<std::size_t>(o.dn_runs.size(), 1) * sizeof(r::DrawCountRange), r::BufferUsage::Storage | r::BufferUsage::Indirect, "occlusion-dn-draws");
    part.next("occlusion-dn-passes");
    const r::BufferHandle frame_words = frame_buffer(bytes_of(frame), r::BufferUsage::Storage, "occlusion-dn-frame");
    const r::BufferHandle table = frame_buffer(bytes_of(o.table), r::BufferUsage::Storage, "occlusion-dn-buckets");
    const r::BufferHandle keys = frame_buffer(bytes_of(o.dn_keys), r::BufferUsage::Storage, "occlusion-dn-runs");
    // 1. phase A's draws at one sample: a bound of the occluders' depth at each pixel centre
    r::TextureDesc cd;
    cd.width = o.width;
    cd.height = o.height;
    cd.format = r::Format::R32Float;
    cd.usage = r::TextureUsage::RenderTarget | r::TextureUsage::Sampled | r::TextureUsage::Bindless;
    cd.name = "occlusion-dn-depth";
    const rg::TextureId occluder_depth = graph.create_texture(cd);
    r::TextureDesc zd = cd;
    zd.format = r::Format::D32Float;
    zd.usage = r::TextureUsage::DepthStencil;
    zd.name = "occlusion-dn-zbuffer";
    const rg::TextureId zbuffer = graph.create_texture(zd);
    {
        rg::PassDesc p;
        p.name = "occlusion-dn-prepass";
        rg::PassAttachment a;
        a.texture = occluder_depth;
        a.load = r::LoadOp::Clear;
        a.store = r::StoreOp::Store;
        a.clear[0] = a.clear[1] = a.clear[2] = a.clear[3] = camera_depth(device_).clear();
        p.colors = {a};
        p.depth.texture = zbuffer;
        p.depth.clear_depth = camera_depth(device_).clear();
        p.depth.load = r::LoadOp::Clear;
        p.depth.store = r::StoreOp::DontCare;
        p.execute = [this, materials](rg::PassContext& ctx) {
            const OcclusionState& os = *occlusion_;
            ctx.list.set_viewport(r::Viewport{0, 0, static_cast<float>(os.width), static_cast<float>(os.height), 0, 1});
            ctx.list.set_scissor(r::Rect{0, 0, os.width, os.height});
            r::PipelineHandle bound;
            std::uint32_t bound_material = kNone;
            BindlessWindowTracker windows(ctx.list, &window_switches_);
            for (std::size_t di = 0; di < os.prepass_draws.size() && di < os.dn_prepass.size(); ++di) {
                const OcclusionState::Draw& d = os.prepass_draws[di];
                const r::PipelineHandle pipe = os.dn_prepass[di];
                if (!pipe.valid()) continue;
                const Bucket& b = buckets_[d.bucket];
                windows.use(b.window);
                if (pipe != bound) {
                    ctx.list.set_pipeline(pipe);
                    bind_material_program(ctx.list, b.program, b.variant & ~static_cast<std::uint32_t>(kLitDebug), MaterialPass::Occlusion, materials);
                    bound = pipe;
                    bound_material = kNone;
                }
                if (b.material != bound_material) { bind_material_record(ctx.list, b.program, b.variant & ~static_cast<std::uint32_t>(kLitDebug), MaterialPass::Occlusion, b.material); bound_material = b.material; }
                const GpuLod& lod = meshes_->mesh(b.mesh)->lods[b.lod];
                if (d.run != kNone) bind_run_streams(ctx.list, b);
                else bind_mesh_streams(ctx.list, b, lod);
                const std::uint32_t base = d.run != kNone ? 0u : static_cast<std::uint32_t>(occlusion_list_base_ + os.places[d.k]);
                const GpuDrawPush push{base, kNone, 0, 0, MaterialStore::gpu_index(b.material), kNone, kNone, 0, b.draw_base, b.draw_stride, graph_instance_base_};
                ctx.list.push_constants(push_bytes(push));
                if (d.run != kNone) {
                    const DrawRun& run = os.runs_a[d.run];
                    run_commands_.fetch_add(1, std::memory_order_relaxed);
                    ctx.list.draw_indexed_indirect_count(os.draws_a, run.first, os.draws_a, os.ranges_a_at + static_cast<std::uint64_t>(run.range) * sizeof(r::DrawCountRange), run.count);
                } else {
                    ctx.list.draw_indexed_indirect(os.args, static_cast<std::uint64_t>(d.k) * kArgWords * 4, 1, kArgWords * 4);
                }
            }
        };
        (void)graph.add_pass(std::move(p));
    }
    // 2. its pyramid, 3. every tested entry against it
    o.dn_pyramid = add_depth_pyramid(graph, occluder_depth, o.width, o.height, 1);
    if (!o.dn_pyramid.valid()) { occlusion_dn_active_ = false; if (cam.submitted != kNone) lt.dn_active = false; return; }
    rg::PassDesc p;
    p.name = "occlusion-dn-test";
    p.queue = r::QueueType::Graphics;
    p.side_effects = true;
    p.reads = {rg::ResourceUse{o.dn_pyramid.buffer, rg::Access::ShaderRead}};
    const rg::BufferId pyramid_id = o.dn_pyramid.buffer;
    const r::BufferHandle source = cull_args().valid() ? cull_args() : o.dummy;
    const KernelBindings bind{frame_words, table, source, store_buffer_, o.dn_args, o.dummy, o.dummy, keys, o.dn_draws};
    const auto runs = static_cast<std::uint32_t>(o.dn_runs.size());
    p.execute = [this, bind, runs, pyramid_id](rg::PassContext& ctx) {
        const OcclusionState& os = *occlusion_;
        KernelBindings b = bind;
        b.pyramid = ctx.buffer(pyramid_id);
        list_barriers(ctx.list, b, true, false);
        os.run_steps(ctx.list, kTest, os.walk, 0, os.walk.groups(), b);
        os.place(ctx.list, os.walk, true, b);
        os.run_draws(ctx.list, runs, b);
        list_barriers(ctx.list, b, false, true);
    };
    const r::BufferHandle late_buffer = lt.buffer, args = o.dn_args;
    const std::uint64_t counts_at = static_cast<std::uint64_t>(nb) * 3 * kArgWords * 4, counts_bytes = static_cast<std::uint64_t>(nb) * kCountWords * 4, dn_at = lt.dn_at;
    if (cam.submitted != kNone) p.epilogue = [args, late_buffer, counts_at, counts_bytes, dn_at, done = lt.dn_done](rg::PassContext& ctx) {
        const r::BufferBarrier to_copy[] = {{args, r::ResourceState::IndirectArgument, r::ResourceState::CopySource}};
        ctx.list.barrier({}, to_copy);
        ctx.list.copy_buffer(args, counts_at, late_buffer, dn_at, counts_bytes);
        const r::BufferBarrier back[] = {{args, r::ResourceState::CopySource, r::ResourceState::IndirectArgument}};
        ctx.list.barrier({}, back);
        if (done) done->store(true, std::memory_order_release);
    };
    (void)graph.add_pass(std::move(p));
    stats_.occlusion_depth_normals_own = true;
}

std::uint32_t Renderer::shadow_draw_base(const Bucket& b, std::size_t bi) const noexcept {
    const std::uint32_t k = occlusion_shadows_active_ && bi < occlusion_shadow_of_.size() ? occlusion_shadow_of_[bi] : kRunNone;
    if (k == kRunNone) return instance_base(b);
    return static_cast<std::uint32_t>(occlusion_list_base_ + occlusion_->shadow_list_base + occlusion_->shadow_places[k]);
}

bool Renderer::draw_shadow_tested(r::CommandList& list, std::size_t bi) const {
    const std::uint32_t k = occlusion_shadows_active_ && bi < occlusion_shadow_of_.size() ? occlusion_shadow_of_[bi] : kRunNone;
    if (k == kRunNone) return false;
    list.draw_indexed_indirect(occlusion_->shadow_args, (static_cast<std::uint64_t>(occlusion_->shadow_count) + k) * kArgWords * 4, 1, kArgWords * 4);
    return true;
}

void Renderer::draw_shadow_run(r::CommandList& list, std::uint32_t run) const {
    const std::uint32_t ob = occlusion_shadows_active_ && run < occlusion_shadow_runs_.size() ? occlusion_shadow_runs_[run] : kRunNone;
    if (ob == kRunNone) { draw_run(list, run); return; }
    const OcclusionState& o = *occlusion_;
    const DrawRun& d = o.shadow_runs[ob];
    run_commands_.fetch_add(1, std::memory_order_relaxed);
    list.draw_indexed_indirect_count(o.shadow_draws, d.first, o.shadow_draws, o.shadow_ranges_at + static_cast<std::uint64_t>(d.range) * sizeof(r::DrawCountRange), d.count);
}

std::uint32_t Renderer::depth_normals_draw_base(const Bucket& b, std::size_t i) const noexcept {
    if (!occlusion_dn_active_) return instance_base(b);
    const std::uint32_t k = i < occlusion_of_.size() ? occlusion_of_[i] : kRunNone;
    if (k == kRunNone) return instance_base(b);
    if (!occlusion_->dn_own) return camera_draw_base(b, i);
    return static_cast<std::uint32_t>(occlusion_list_base_ + occlusion_->dn_list_base + occlusion_->places[k]);
}

void Renderer::draw_depth_normals_bucket(r::CommandList& list, const Bucket& b, std::size_t i, const GpuLod& lod, const RenderSettings& settings) const {
    if (b.count_args.valid()) { list.draw_indexed_indirect(b.count_args, b.count_args_offset, 1, 20); return; }
    const std::uint32_t k = occlusion_dn_active_ && i < occlusion_of_.size() ? occlusion_of_[i] : kRunNone;
    if (k != kRunNone) {
        const r::BufferHandle args = occlusion_->dn_own ? occlusion_->dn_args : occlusion_->args;
        list.draw_indexed_indirect(args, (static_cast<std::uint64_t>(occlusion_->buckets) + k) * kArgWords * 4, 1, kArgWords * 4);
        return;
    }
    if (settings.indirect) {
        if (b.gpu_arg != kNone) list.draw_indexed_indirect(cull_args(), static_cast<std::uint64_t>(b.gpu_arg) * 20, 1, 20);
        else list.draw_indexed_indirect(indirect_buffer_, i * 20, 1, 20);
        return;
    }
    list.draw_indexed(b.index_count != 0 ? b.index_count : lod.index_count, b.instance_count, b.first_index, static_cast<std::int32_t>(b.base_vertex), 0);
}

void Renderer::draw_depth_normals_run(r::CommandList& list, std::uint32_t run) const {
    if (!occlusion_dn_active_) { draw_run(list, run); return; }
    if (!occlusion_->dn_own) { draw_camera_run(list, run); return; }
    const std::uint32_t ob = run < occlusion_dn_runs_.size() ? occlusion_dn_runs_[run] : kRunNone;
    if (ob == kRunNone) { draw_run(list, run); return; }
    const OcclusionState& o = *occlusion_;
    const DrawRun& d = o.dn_runs[ob];
    run_commands_.fetch_add(1, std::memory_order_relaxed);
    list.draw_indexed_indirect_count(o.dn_draws, d.first, o.dn_draws, o.dn_ranges_at + static_cast<std::uint64_t>(d.range) * sizeof(r::DrawCountRange), d.count);
}

std::uint32_t Renderer::camera_draw_base(const Bucket& b, std::size_t i) const noexcept {
    const std::uint32_t k = occlusion_active_ && i < occlusion_of_.size() ? occlusion_of_[i] : kRunNone;
    if (k == kRunNone) return instance_base(b);
    return static_cast<std::uint32_t>(occlusion_list_base_ + occlusion_entries_ + occlusion_->places[k]);
}

void Renderer::draw_camera_bucket(r::CommandList& list, const Bucket& b, std::size_t i, const GpuLod& lod, const RenderSettings& settings) const {
    if (b.count_args.valid()) { list.draw_indexed_indirect(b.count_args, b.count_args_offset, 1, 20); return; }
    const std::uint32_t k = occlusion_active_ && i < occlusion_of_.size() ? occlusion_of_[i] : kRunNone;
    if (k != kRunNone) { list.draw_indexed_indirect(occlusion_->args, (static_cast<std::uint64_t>(occlusion_->buckets) + k) * kArgWords * 4, 1, kArgWords * 4); return; }
    if (settings.indirect) {
        if (b.gpu_arg != kNone) list.draw_indexed_indirect(cull_args(), static_cast<std::uint64_t>(b.gpu_arg) * 20, 1, 20);
        else list.draw_indexed_indirect(indirect_buffer_, i * 20, 1, 20);
        return;
    }
    list.draw_indexed(b.index_count != 0 ? b.index_count : lod.index_count, b.instance_count, b.first_index, static_cast<std::int32_t>(b.base_vertex), 0);
}

void Renderer::draw_camera_run(r::CommandList& list, std::uint32_t run) const {
    const std::uint32_t ob = occlusion_active_ && run < occlusion_runs_.size() ? occlusion_runs_[run] : kRunNone;
    if (ob == kRunNone) { draw_run(list, run); return; }
    const OcclusionState& o = *occlusion_;
    const DrawRun& d = o.runs_b[ob];
    run_commands_.fetch_add(1, std::memory_order_relaxed);
    list.draw_indexed_indirect_count(o.draws_b, d.first, o.draws_b, o.ranges_b_at + static_cast<std::uint64_t>(d.range) * sizeof(r::DrawCountRange), d.count);
}

// Debug view 18 (the pyramid at settings.occlusion_view_level) and 19 (the culled entries over the image), on the resolved colour.
void Renderer::occlusion_view(rg::Graph& graph, rg::TextureId color, const RenderSettings& settings) {
    if (!occlusion_active_) return;
    OcclusionState& o = *occlusion_;
    const std::uint32_t width = settings.width, height = settings.height;
    if (settings.debug_view == 18 && o.pyramid_view != nullptr && program_ready_off_frame(*o.pyramid_view)) {
        o.view_frame_slot = o.pyramid_view->fs->slot("gOccFrame");
        o.view_pyramid_slot = o.pyramid_view->fs->slot("gOccPyramid");
        rg::PassDesc p;
        p.name = "occlusion-pyramid-view";
        rg::PassAttachment a;
        a.texture = color;
        a.load = r::LoadOp::Load;
        a.store = r::StoreOp::Store;
        p.colors = {a};
        p.reads = {rg::ResourceUse{o.pyramid.buffer, rg::Access::ShaderRead}};
        const rg::BufferId pyramid_id = o.pyramid.buffer;
        const r::BufferHandle frame_words = o.frame_words;
        const std::uint32_t level = settings.occlusion_view_level;
        p.execute = [this, pyramid_id, frame_words, level, width, height](rg::PassContext& ctx) {
            const OcclusionState& os = *occlusion_;
            ctx.list.set_viewport(r::Viewport{0, 0, static_cast<float>(width), static_cast<float>(height), 0, 1});
            ctx.list.set_scissor(r::Rect{0, 0, width, height});
            ctx.list.set_pipeline(os.pyramid_view->pipeline());
            ctx.list.set_parameter_buffer(r::BindingKind::StorageBuffer, os.view_frame_slot, frame_words, 0);
            ctx.list.set_parameter_buffer(r::BindingKind::StorageBuffer, os.view_pyramid_slot, ctx.buffer(pyramid_id), 0);
            const std::uint32_t push[4] = {level, 0, 0, 0};
            ctx.list.push_constants(std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t*>(push), sizeof push));
            ctx.list.draw(3, 1, 0, 0);
        };
        (void)graph.add_pass(std::move(p));
    }
    if (settings.debug_view == 19 && !o.culled_draws.empty()) {
        rg::PassDesc p;
        p.name = "occlusion-culled-view";
        rg::PassAttachment a;
        a.texture = color;
        a.load = r::LoadOp::Load;
        a.store = r::StoreOp::Store;
        p.colors = {a};
        const r::BufferHandle materials = materials_->buffer();
        p.execute = [this, materials, width, height](rg::PassContext& ctx) {
            const OcclusionState& os = *occlusion_;
            ctx.list.set_viewport(r::Viewport{0, 0, static_cast<float>(width), static_cast<float>(height), 0, 1});
            ctx.list.set_scissor(r::Rect{0, 0, width, height});
            BindlessWindowTracker windows(ctx.list, &window_switches_);
            for (const OcclusionState::Draw& d : os.culled_draws) {
                if (!d.pipeline.valid()) continue;
                const Bucket& b = buckets_[d.bucket];
                windows.use(b.window);
                ctx.list.set_pipeline(d.pipeline);
                bind_material_program(ctx.list, b.program, b.variant & ~static_cast<std::uint32_t>(kLitDebug), MaterialPass::Occlusion, materials);
                bind_material_record(ctx.list, b.program, b.variant & ~static_cast<std::uint32_t>(kLitDebug), MaterialPass::Occlusion, b.material);
                bind_mesh_streams(ctx.list, b, meshes_->mesh(b.mesh)->lods[b.lod]);
                const GpuDrawPush push{static_cast<std::uint32_t>(occlusion_list_base_ + 2 * occlusion_entries_ + os.places[d.k]), kNone, 0, 0, MaterialStore::gpu_index(b.material), kNone, kNone, 0, b.draw_base, b.draw_stride, graph_instance_base_};
                ctx.list.push_constants(push_bytes(push));
                ctx.list.draw_indexed_indirect(os.args, (2 * static_cast<std::uint64_t>(os.buckets) + d.k) * kArgWords * 4, 1, kArgWords * 4);
            }
        };
        (void)graph.add_pass(std::move(p));
    }
}

// After a frame the device finished (an offscreen render): its own counts replace the late ones it took.
// The diagnostic has read the lists with the device idle. Leave this slot for the camera's ordinary Auto decision.
RenderStats Renderer::view_occlusion() const {
    if (!occlusion_ || !occlusion_active_) return stats_;
    const auto it = occlusion_->cameras.find(occlusion_->camera);
    if (it == occlusion_->cameras.end()) return stats_;
    const auto& cam = it->second;
    if (cam.submitted >= cam.late.size()) return stats_;
    const auto& slot = cam.late[cam.submitted];
    if (!slot.pending || !slot.done || !slot.done->load(std::memory_order_acquire)) return stats_;
    RenderStats sample{};
    (void)apply_late(device_, sample, slot);
    return sample;
}

void Renderer::occlusion_settle() {
    if (!occlusion_ || !occlusion_active_) return;
    OcclusionState& o = *occlusion_;
    const auto it = o.cameras.find(o.camera);
    if (it == o.cameras.end() || it->second.submitted >= it->second.late.size()) return;
    OcclusionLate& lt = it->second.late[it->second.submitted];
    if (!lt.pending || !lt.done || !lt.done->load(std::memory_order_acquire)) return;
    lt.read.ask(device_, lt.buffer);
    // a device that answers later: the frame keeps the late counts it took, its own come on the slot's turn
    if (!lt.read.ready(device_)) { it->second.submitted = kNone; return; }
    stats_.occlusion_tested = stats_.occlusion_culled = stats_.occlusion_phase_one = stats_.occlusion_phase_two = 0;
    stats_.occlusion_tested_triangles = stats_.occlusion_culled_triangles = stats_.occlusion_phase_one_triangles = 0;
    stats_.occlusion_shadow_froxels = stats_.occlusion_shadow_casters_tested = stats_.occlusion_shadow_casters_culled = 0;
    stats_.occlusion_shadow_tested_triangles = stats_.occlusion_shadow_culled_triangles = 0;
    stats_.occlusion_depth_normals_culled = 0;
    stats_.occlusion_depth_normals_culled_triangles = 0;
    const LateApplied applied = apply_late(device_, stats_, lt);
    const auto hidden = vegetation_source_ ? vegetation_source_->feedback().hidden : 0;
    if (o.auto_mode && stats_.occlusion_culled_triangles + hidden < kOcclusionAutoTriangles) it->second.paused_until = o.frames + 1 + kOcclusionAutoPause;
    if (applied.shadows && o.shadow_auto && stats_.occlusion_shadow_culled_triangles < kOcclusionAutoTriangles) it->second.shadows_paused_until = o.frames + 1 + kOcclusionAutoPause;
    if (applied.dn_own && o.dn_auto && stats_.occlusion_depth_normals_culled_triangles < kOcclusionAutoTriangles) it->second.dn_paused_until = o.frames + 1 + kOcclusionAutoPause;
    lt.pending = false;
    lt.read.clear();
    it->second.submitted = kNone;
}

bool Renderer::occlusion_lists(std::vector<OcclusionList>& out, std::string& error, std::vector<std::vector<std::uint32_t>>* shadows) {
    out.clear();
    if (!occlusion_ || !occlusion_active_) { error = "the last frame drew without occlusion culling"; return false; }
    const OcclusionState& o = *occlusion_;
    device_.wait_idle();
    const auto read = [&](r::BufferHandle from, r::ResourceState rest, const std::vector<std::array<std::uint64_t, 2>>& ranges, std::vector<std::uint32_t>& words) {
        std::uint64_t total = 0;
        for (const auto& range : ranges) total += range[1];
        words.assign(static_cast<std::size_t>(total / 4), 0u);
        if (total == 0) return true;
        r::BufferDesc rb;
        rb.size = std::max<std::uint64_t>(total, 256);
        rb.memory = r::MemoryKind::Readback;
        rb.usage = r::BufferUsage::CopyDest;
        rb.name = "occlusion-readback";
        const r::BufferHandle readback = device_.create_buffer(rb);
        r::CommandList* cl = device_.create_command_list(r::QueueType::Graphics, "occlusion-readback");
        cl->begin();
        const r::BufferBarrier to_copy[] = {{from, rest, r::ResourceState::CopySource}};
        cl->barrier({}, to_copy);
        std::uint64_t at = 0;
        for (const auto& range : ranges) {
            if (range[1] != 0) cl->copy_buffer(from, range[0], readback, at, range[1]);
            at += range[1];
        }
        const r::BufferBarrier back[] = {{from, r::ResourceState::CopySource, rest}};
        cl->barrier({}, back);
        cl->end();
        r::CommandList* lists[] = {cl};
        device_.wait(r::QueueType::Graphics, device_.submit(r::QueueType::Graphics, lists));
        const void* mapped = device_.map(readback);
        if (mapped != nullptr) std::memcpy(words.data(), mapped, static_cast<std::size_t>(total));
        device_.unmap(readback);
        device_.destroy_command_list(cl);
        device_.destroy(readback);
        return mapped != nullptr;
    };
    std::vector<std::uint32_t> args;
    if (!read(o.args, r::ResourceState::IndirectArgument, {{0, static_cast<std::uint64_t>(o.buckets) * 2 * kArgWords * 4}}, args)) { error = "the occlusion arguments do not map"; return false; }
    // only the entries the lists hold: every byte read back was written this frame
    std::vector<std::array<std::uint64_t, 2>> ranges;
    for (std::uint32_t k = 0; k < o.buckets; ++k) {
        ranges.push_back({(occlusion_list_base_ + o.places[k]) * 8, static_cast<std::uint64_t>(args[k * kArgWords + 1]) * 8});
        ranges.push_back({(occlusion_list_base_ + occlusion_entries_ + o.places[k]) * 8, static_cast<std::uint64_t>(args[(o.buckets + k) * kArgWords + 1]) * 8});
    }
    std::vector<std::uint32_t> entries;
    if (!read(store_buffer_, r::ResourceState::Common, ranges, entries)) { error = "the occlusion lists do not map"; return false; }
    const std::uint32_t step = store_record_step();
    std::size_t at = 0;
    const auto slots = [&](std::uint32_t count, std::vector<std::uint32_t>& to) {
        for (std::uint32_t e = 0; e < count; ++e, at += 2) {
            const std::uint32_t word = entries[at] & kVisibleIndex;
            to.push_back(word >= step ? (word - step) / 15 : kNone);
        }
    };
    for (std::uint32_t k = 0; k < o.buckets; ++k) {
        const Bucket& b = buckets_[o.camera_buckets[k]];
        OcclusionList l;
        l.material = b.material;
        l.mesh = b.mesh;
        l.lod = b.lod;
        slots(args[k * kArgWords + 1], l.phase_a);
        slots(args[(o.buckets + k) * kArgWords + 1], l.phase_b);
        if (shadows && occlusion_dn_active_ && !o.dn_own) l.depth = l.phase_b;
        out.push_back(std::move(l));
    }
    if (shadows == nullptr) return true;
    const auto extra = [&](r::BufferHandle buffer, const auto& places, std::uint32_t n, std::uint64_t base, auto destination) {
        const std::uint64_t bytes = static_cast<std::uint64_t>(n) * kArgWords * 4;
        if (!read(buffer, r::ResourceState::IndirectArgument, {{bytes, bytes}}, args)) return false;
        ranges.clear();
        for (std::uint32_t k = 0; k < n; ++k)
            ranges.push_back({(occlusion_list_base_ + base + places[k]) * 8, static_cast<std::uint64_t>(args[k * kArgWords + 1]) * 8});
        if (!read(store_buffer_, r::ResourceState::Common, ranges, entries)) return false;
        at = 0;
        for (std::uint32_t k = 0; k < n; ++k) slots(args[k * kArgWords + 1], destination(k));
        return true;
    };
    if (occlusion_dn_active_ && o.dn_own && !extra(o.dn_args, o.places, o.buckets, o.dn_list_base,
        [&](std::uint32_t k) -> auto& { return out[k].depth; })) { error = "depth lists did not map"; return false; }
    if (occlusion_shadows_active_) {
        shadows->resize(o.shadow_count);
        if (!extra(o.shadow_args, o.shadow_places, o.shadow_count, o.shadow_list_base,
            [&](std::uint32_t k) -> auto& { return (*shadows)[k]; })) { error = "shadow lists did not map"; return false; }
    }
    return true;
}

}  // namespace jage::renderer
