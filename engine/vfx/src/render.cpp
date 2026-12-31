// The renderer's particle source (manual 31, "Drawing").
#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <limits>
#include <map>
#include <mutex>
#include <set>
#include <span>
#include <tuple>
#include <unordered_map>
#include <unordered_set>

#include "jage/assets/assets.hpp"
#include "jage/core/diagnostics.hpp"
#include "jage/core/hash.hpp"
#include "jage/core/profiler.hpp"
#include "jage/platform/confine.hpp"
#include "jage/platform/file.hpp"
#include "jage/platform/time.hpp"
#include "jage/renderer/decals.hpp"
#include "jage/renderer/renderer.hpp"
#include "jage/renderer/runtime_texture.hpp"
#include "jage/rhi/shader_code.hpp"
#include "jage/shaders/compiler.hpp"
#include "jage/vfx/curves.hpp"
#include "jage/vfx/graph.hpp"
#include "jage/core/hash.hpp"
#include "jage/vfx/graph_gpu.hpp"
#include "jage/vfx/particle_graph.hpp"
#include "jage/vfx/sample_assets.hpp"
#include "cpu_records.hpp"
#include "graph_system.hpp"
#include "jage/vfx/sprites.hpp"
#include "jage/vfx/vfx.hpp"

namespace jage::vfx {
namespace {
namespace r = rhi;
namespace rg = rendergraph;
using renderer::GpuVertex;
using renderer::Mat4;

constexpr std::uint32_t kCurveSamples = 32;
enum GpuCurve : std::uint32_t { cGravity, cVelX, cVelY, cVelZ, cSpeedMod, cLimit, cDrag, cForceX, cForceY, cForceZ, cSize, cSizeSpeed, cRotation, cRotationSpeed, cNoiseStrength, cNoisePosition, cNoiseRotation, cNoiseSize, cSheetFrame, cNoiseScroll, kGpuCurves };
static_assert(kGpuCurves * kCurveSamples * 2 == 1280, "kGradientTables of vfx_particles.slang");
enum : std::uint32_t { kMVelocity = 1u, kMLimit = 2u, kMForce = 4u, kMColor = 8u, kMColorSpeed = 16u, kMSize = 32u, kMSizeSpeed = 64u, kMRotation = 128u, kMRotationSpeed = 256u, kMNoise = 512u, kMCollision = 1024u, kMDepth = 2048u, kMSheet = 4096u, kMVelocityWorld = 8192u, kMForceWorld = 16384u, kMShift = 32768u };

struct SimParams {
    float emitter[16], previous[4], shape_m[16], shape_rot[4], gravity_dt[4], lifetime_speed[4], size_rotation[4], color_min[4], color_max[4];
    float shape0[4], shape1[4], shape2[4], shape3[4], box[4];
    std::uint32_t counts[4], flags[4];
    float clock[4], limit[4], noise[4], noise2[4], collision[4], collision2[4], planes[16], depth_vp[16], depth_view[16], depth_info[4], depth_info2[4];
    float speed_ranges[4], speed_ranges2[4], sheet[4], sheet2[4], sheet3[4];
    float shift[12];
    std::uint32_t births[4];
};
static_assert(sizeof(SimParams) == 51 * 16, "SimParams matches vfx_particles.slang");
using Record = ExpandRecord;

// a graph output instance in any world the renderer draws: the world, the entity, the system and the output
std::uint64_t graph_output_key(std::uint64_t world, std::uint64_t entity, std::uint32_t system, std::uint32_t output) noexcept {
    return core::hash_combine(world, (entity << 16) ^ (static_cast<std::uint64_t>(system) << 8) ^ (static_cast<std::uint64_t>(output) << 2));
}

inline float srgb_to_linear(float c) noexcept { return c <= 0.04045f ? c / 12.92f : std::pow((c + 0.055f) / 1.055f, 2.4f); }
// particle colours are sRGB-encoded values (IEC 61966-2-1), linearised here
schema::Color linear_color(const schema::Color& c) noexcept { return {srgb_to_linear(std::clamp(c.r, 0.0f, 1.0f)), srgb_to_linear(std::clamp(c.g, 0.0f, 1.0f)), srgb_to_linear(std::clamp(c.b, 0.0f, 1.0f)), c.a}; }
inline std::uint32_t quantise(float v) noexcept { return static_cast<std::uint32_t>(std::clamp(v, 0.0f, 1.0f) * 255.0f + 0.5f); }
std::uint32_t pack(const schema::Color& c) noexcept { return quantise(c.r) | (quantise(c.g) << 8) | (quantise(c.b) << 16) | (quantise(c.a) << 24); }
inline std::uint32_t linear_byte(float c) noexcept { return quantise(srgb_to_linear(std::clamp(c, 0.0f, 1.0f))); }
// the first input in [0, 1] of each linear byte: the byte of c is the last entry at or below it
struct LinearBytes {
    static constexpr std::uint32_t kBuckets = 1024;  // under one byte step per bucket: the steepest slope is 2.27 * 255 per unit
    float first[256];
    std::uint8_t start[kBuckets + 1];  // the byte at each bucket's lower end
    LinearBytes() noexcept {
        first[0] = 0;
        for (std::uint32_t k = 1; k < 256; ++k) {
            std::uint32_t lo = 0, hi = 0x3f800000u;  // the bits of 0 and 1: linear_byte(1) is 255
            while (lo < hi) {
                const std::uint32_t mid = lo + (hi - lo) / 2;
                float f;
                std::memcpy(&f, &mid, 4);
                if (linear_byte(f) >= k) hi = mid; else lo = mid + 1;
            }
            std::memcpy(&first[k], &lo, 4);
        }
        std::uint32_t k = 0;
        for (std::uint32_t b = 0; b <= kBuckets; ++b) {
            const float low = static_cast<float>(b) / static_cast<float>(kBuckets);
            while (k < 255 && first[k + 1] <= low) ++k;
            start[b] = static_cast<std::uint8_t>(k);
        }
    }
    std::uint32_t operator()(float c) const noexcept {
        if (!(c >= 0.0f && c <= 1.0f)) return linear_byte(c);
        std::uint32_t k = start[static_cast<std::uint32_t>(c * static_cast<float>(kBuckets))];
        while (k < 255 && first[k + 1] <= c) ++k;
        return k;
    }
};
const LinearBytes& linear_bytes() noexcept {
    static const LinearBytes bytes;
    return bytes;
}
// pack(linear_color(c)) without a pow per channel
std::uint32_t pack_linear(const LinearBytes& bytes, const schema::Color& c) noexcept {
    return bytes(c.r) | (bytes(c.g) << 8) | (bytes(c.b) << 16) | (quantise(c.a) << 24);
}
inline float bits(std::uint32_t u) noexcept { float f; std::memcpy(&f, &u, 4); return f; }
inline void put(float* dst, const schema::Vec3& v, float w) noexcept { dst[0] = v.x; dst[1] = v.y; dst[2] = v.z; dst[3] = w; }

void sample_curve(const ParticleCurve& c, std::vector<float>& out, std::uint32_t slot) {
    for (std::uint32_t k = 0; k < kCurveSamples; ++k) {
        const float t = static_cast<float>(k) / static_cast<float>(kCurveSamples - 1);
        out[(slot * kCurveSamples + k) * 2] = evaluate(c, t, 0);
        out[(slot * kCurveSamples + k) * 2 + 1] = evaluate(c, t, 1);
    }
}
void sample_gradient(const ParticleGradient& g, std::vector<float>& out, std::uint32_t slot) {
    for (std::uint32_t k = 0; k < kCurveSamples; ++k) {
        const float t = static_cast<float>(k) / static_cast<float>(kCurveSamples - 1);
        const schema::Color lo = linear_color(evaluate(g, t, 0)), hi = linear_color(evaluate(g, t, 1));
        float* d = &out[((slot * kCurveSamples + k) * 2) * 4];
        d[0] = lo.r; d[1] = lo.g; d[2] = lo.b; d[3] = lo.a;
        d[4] = hi.r; d[5] = hi.g; d[6] = hi.b; d[7] = hi.a;
    }
}

struct Shader {
    shaders::CompileResult result;
    std::vector<r::ShaderBinding> bindings;
    std::unique_ptr<r::ShaderObject> object;
    r::LazyPipeline pipeline;  // made at the first frame that simulates particles
    [[nodiscard]] std::uint32_t slot(std::string_view name) const { for (const r::ShaderBinding& b : bindings) if (b.name == name) return b.slot; return r::kNoParameterSlot; }
};

r::BindingKind binding_kind(shaders::BindingKind k) {
    switch (k) {
        case shaders::BindingKind::ConstantBuffer: return r::BindingKind::ConstantBuffer;
        case shaders::BindingKind::Texture: return r::BindingKind::Texture;
        case shaders::BindingKind::Sampler: return r::BindingKind::Sampler;
        case shaders::BindingKind::StorageTexture: return r::BindingKind::StorageTexture;
        case shaders::BindingKind::PushConstant: return r::BindingKind::PushConstants;
        default: return r::BindingKind::StorageBuffer;
    }
}

// the capture entries' outputs: one GpuVertex in four words, or one index
constexpr std::string_view kVertexCapture[] = {"jage_var_0", "jage_var_1", "jage_var_2", "jage_var_3"};
constexpr std::string_view kIndexCapture[] = {"jage_var_0"};
constexpr const char* kComputeEntries[] = {"csSimulate", "csSimulateLive", "csExpand", "csExpandCompact", "csExpandMesh", "csExpandIndices", "csExpandStrip", "csCountLive", "csScanLive", "csSortDistance"};
constexpr const char* kCaptureEntries[] = {"vsExpand", "vsExpandMesh", "vsExpandIndices"};

// Where compute writes no buffer a draw reads, the expansion runs its vertex entries (vs*) through vertex capture.
bool expands_by_capture(const r::Device& dev) { const r::Capabilities& c = dev.capabilities(); return !(c.compute && c.compute_buffers); }

shaders::CompileRequest particle_request(r::Device& dev, std::string_view entry) {
    const bool vertex = entry.starts_with("vs");
    shaders::CompileRequest req;
    req.source_path = platform::join(platform::join(shaders::engine_library_path(), "vfx"), "vfx_particles.slang");
    req.search_paths.push_back(platform::join(shaders::engine_library_path(), "rhi"));
    req.entry = std::string(entry);
    req.stage = vertex ? shaders::Stage::Vertex : shaders::Stage::Compute;
    req.target = r::shader_target(dev);
    req.site = "vfx/render.cpp";
    return req;
}

std::vector<shaders::CompileRequest> particle_requests(r::Device& dev) {
    const bool capture = expands_by_capture(dev);
    if (capture && !dev.capabilities().vertex_capture) return {};
    const std::span<const char* const> entries = capture ? std::span<const char* const>(kCaptureEntries) : std::span<const char* const>(kComputeEntries);
    std::vector<shaders::CompileRequest> reqs;
    reqs.reserve(entries.size());
    for (const char* entry : entries) reqs.push_back(particle_request(dev, entry));
    return reqs;
}

void precompile_particle_shaders(r::Device& dev) {
    if (shaders::compiler_available()) shaders::precompile_batch(particle_requests(dev));
}
void view_shaders(renderer::Renderer& r) {
    for (shaders::CompileRequest& req : particle_requests(r.device())) r.queue_census_shader(std::move(req));
}

bool build_request(r::Device& dev, const shaders::CompileRequest& req, std::string_view file, std::string_view label, Shader& out, std::string& error) {
    const std::string_view entry = req.entry;
    const bool vertex = entry.starts_with("vs");
    const shaders::UncheckedAnswers for_a_frame;
    out.result = shaders::compile(req);
    if (!out.result.ok) { error = std::string(file) + " " + std::string(entry) + ": " + out.result.diagnostics; return false; }
    for (const shaders::Binding& b : out.result.bindings) out.bindings.push_back(r::ShaderBinding{b.name, binding_kind(b.kind), b.set, b.slot, b.size, b.writable, b.texture});
    r::ShaderDesc sd;
    sd.stage = vertex ? r::ShaderStage::Vertex : r::ShaderStage::Compute;
    sd.code = out.result.code;
    sd.entry = shaders::entry_function_name(entry);
    sd.bindings = out.bindings;
    if (out.result.threadgroup.size() == 3) for (int i = 0; i < 3; ++i) sd.threadgroup[i] = out.result.threadgroup[static_cast<std::size_t>(i)];
    sd.code_hash = out.result.key;
    sd.name = label;
    out.object = dev.create_shader(sd);
    if (out.object == nullptr) { error = "create_shader failed for " + std::string(file) + " " + std::string(entry); return false; }
    const r::RecordGroup group(renderer::particle_pipeline_group());
    if (vertex) {
        r::GraphicsPipelineDesc pd;
        pd.vertex = out.object.get();
        pd.capture_outputs = entry == "vsExpandIndices" ? std::span<const std::string_view>(kIndexCapture) : std::span<const std::string_view>(kVertexCapture);
        pd.name = "vfx-particles-capture";
        out.pipeline.describe(dev, pd);
        return true;
    }
    r::ComputePipelineDesc cd;
    cd.compute = out.object.get();
    cd.name = label;
    out.pipeline.describe(dev, cd);
    return true;
}
bool build(r::Device& dev, std::string_view entry, Shader& out, std::string& error) { return build_request(dev, particle_request(dev, entry), "vfx_particles.slang", "vfx-particles", out, error); }

// ---- the VFX graph's GPU form (manual 49, "The GPU form") ----
constexpr const char* kGraphEntries[] = {"csSimulate", "csSimulateLive"};
std::string graph_path(const graph::GpuProgram& gp) {
    char name[40];
    std::snprintf(name, sizeof name, "vg_%016llx.slang", static_cast<unsigned long long>(gp.hash));
    return platform::join(platform::join(shaders::cache_directory(), "vfx"), name);
}
// a generated program's entry: its file in the shader cache, its imports from the vfx and rhi libraries
shaders::CompileRequest graph_request(shaders::Target target, const std::string& path, std::string_view entry, std::string_view profile = {}) {
    shaders::CompileRequest req;
    req.source_path = path;
    req.search_paths.push_back(platform::join(shaders::engine_library_path(), "vfx"));
    req.search_paths.push_back(platform::join(shaders::engine_library_path(), "rhi"));
    req.entry = std::string(entry);
    req.stage = shaders::Stage::Compute;
    req.target = target;
    req.profile = std::string(profile);
    req.site = "vfx/render.cpp";
    return req;
}
// a generated program's frame header: GraphFrame of vfx_sim.slang
struct GraphFrameData {
    std::uint32_t counts[4], info[4];
    float time[4];
    std::uint32_t more[4], offsets[4];
    float emitter[16], shift[12], depth_vp[16], depth_view[16], depth_info[4], depth_info2[4];
    float local[16];
    std::uint32_t color[4];
};
static_assert(sizeof(GraphFrameData) == graph::kGraphFrameVectors * 16, "GraphFrameData matches vfx_sim.slang");
GraphFrameData graph_header(const graph::GpuProgram& gp, std::uint32_t first, std::uint32_t spawn, std::uint32_t seed, float dt, float total, const scene::Mat4& local_to_world) {
    GraphFrameData h{};
    h.counts[0] = gp.capacity; h.counts[1] = first; h.counts[2] = spawn; h.counts[3] = seed;
    h.info[0] = gp.rows; h.info[1] = gp.outputs;
    h.time[0] = dt; h.time[1] = total; h.time[2] = h.time[3] = 1.0f;
    std::memcpy(h.emitter, local_to_world.m, 64);
    const scene::Mat4 inv = local_to_world.inverse();
    std::memcpy(h.local, inv.m, 64);
    return h;
}

struct Tracked { r::BufferHandle buffer; r::ResourceState state = r::ResourceState::Common; std::uint64_t size = 0; };

// `zeroed` false for a buffer whose every range is written before it is read: a growth or shrink uploads nothing
void ensure(r::Device& dev, Tracked& t, std::uint64_t size, std::uint32_t usage, std::string_view name, bool zeroed = true) {
    if (t.buffer.valid() && t.size >= size) return;
    if (t.buffer.valid()) dev.destroy(t.buffer);
    r::BufferDesc d;
    d.size = std::max<std::uint64_t>(size, 16);
    d.usage = usage;
    d.memory = r::MemoryKind::Device;
    d.name = name;
    if (zeroed) {
        const std::vector<std::uint8_t> zero(static_cast<std::size_t>(d.size), 0);
        t.buffer = dev.create_buffer(d, zero);
    } else {
        t.buffer = dev.create_buffer(d);
    }
    t.state = r::ResourceState::Common;
    t.size = d.size;
}

// The GPU path's records, with one live word per slot after them when the expansion compacts.
std::uint64_t records_size(std::uint32_t cap, bool words) {
    return static_cast<std::uint64_t>(cap) * sizeof(Record) + (words ? static_cast<std::uint64_t>((cap + 3) / 4) * 16 : 0);
}

// First-fit ranges of units in a buffer that grows at its end; a range keeps its place while the buffer grows.
class Ranges {
public:
    [[nodiscard]] std::uint64_t size() const noexcept { return size_; }
    [[nodiscard]] std::uint64_t taken() const noexcept { return size_ - free_units_; }
    bool take(std::uint64_t n, std::uint64_t& at) {
        for (auto it = free_.begin(); it != free_.end(); ++it) {
            if (it->second < n) continue;
            at = it->first;
            const std::uint64_t left = it->second - n;
            free_.erase(it);
            if (left > 0) free_[at + n] = left;
            free_units_ -= n;
            return true;
        }
        return false;
    }
    void give(std::uint64_t at, std::uint64_t n) {
        free_units_ += n;
        auto it = free_.emplace(at, n).first;
        if (const auto next = std::next(it); next != free_.end() && at + it->second == next->first) { it->second += next->second; free_.erase(next); }
        if (it != free_.begin()) {
            const auto prev = std::prev(it);
            if (prev->first + prev->second == at) { prev->second += it->second; free_.erase(it); }
        }
    }
    void grow(std::uint64_t to) { if (to > size_) { give(size_, to - size_); size_ = to; } }

private:
    std::map<std::uint64_t, std::uint64_t> free_;  // first unit -> units
    std::uint64_t size_ = 0, free_units_ = 0;
};

// An arena shrinks once under a quarter of it was taken for this many renderer frames in a row, to twice what is taken.
constexpr std::uint32_t kShrinkFrames = 120;
[[nodiscard]] std::uint64_t shrunk_size(const Ranges& r, std::uint64_t smallest) {
    return r.taken() == 0 ? 0 : std::max<std::uint64_t>(smallest, r.taken() * 2);
}
[[nodiscard]] bool wants_shrink(const Ranges& r, std::uint64_t smallest) { return r.taken() * 4 < r.size() && shrunk_size(r, smallest) < r.size(); }

// One expansion pass's jobs (vfx_particles.slang, BatchJob): ExpandParams, then where the job reads and writes and its thread groups.
struct BatchJob { ExpandParams e; std::uint32_t places[4]; std::uint32_t groups[4]; };
static_assert(sizeof(BatchJob) == 18 * 16, "BatchJob matches vfx_particles.slang");
// a dispatch's push constants (BatchPush)
struct BatchDispatch { std::uint32_t groups[4]; };
constexpr std::uint32_t kGroupsX = 65535;  // batch_group in vfx_particles.slang

// gBatch: the jobs, the job of each thread group of the dispatches, the CPU path's records
struct Batch {
    std::vector<BatchJob> jobs;
    std::vector<std::uint32_t> table;
    std::vector<Record> cpu;
    std::vector<std::uint32_t> cpu_jobs;  // jobs whose first record counts in `cpu`
    std::vector<BatchDispatch> dispatches;
    std::uint32_t add_job(const ExpandParams& e) {
        BatchJob b{};
        b.e = e;
        jobs.push_back(b);
        return static_cast<std::uint32_t>(jobs.size() - 1);
    }
    void add_records(std::uint32_t job, std::span<const Record> records) {
        jobs[job].places[0] = static_cast<std::uint32_t>(cpu.size() * 4);
        jobs[job].places[1] = 1;
        cpu_jobs.push_back(job);
        cpu.insert(cpu.end(), records.begin(), records.end());
    }
    std::uint32_t add_groups(std::uint32_t job, std::uint32_t groups) {
        const auto first = static_cast<std::uint32_t>(table.size());
        table.insert(table.end(), groups, job);
        return first;
    }
    void add_dispatch(std::uint32_t first, std::uint32_t groups) {
        BatchDispatch d{};
        d.groups[0] = first;
        d.groups[1] = groups;
        dispatches.push_back(d);
    }
    // the upload: the table after the jobs and the records after the table, each job's first record counted from the start
    std::vector<std::uint8_t> bytes() {
        const std::uint64_t table_at = jobs.size() * (sizeof(BatchJob) / 16), cpu_at = table_at + (table.size() + 3) / 4;
        for (BatchDispatch& d : dispatches) d.groups[2] = static_cast<std::uint32_t>(table_at);
        for (const std::uint32_t j : cpu_jobs) jobs[j].places[0] += static_cast<std::uint32_t>(cpu_at);
        std::vector<std::uint8_t> out(static_cast<std::size_t>(cpu_at * 16 + cpu.size() * sizeof(Record)), 0);
        if (!jobs.empty()) std::memcpy(out.data(), jobs.data(), jobs.size() * sizeof(BatchJob));
        if (!table.empty()) std::memcpy(out.data() + table_at * 16, table.data(), table.size() * 4);
        if (!cpu.empty()) std::memcpy(out.data() + cpu_at * 16, cpu.data(), cpu.size() * sizeof(Record));
        return out;
    }
};

struct BatchBind { std::string_view name; r::BufferHandle buffer; std::uint64_t offset = 0; };
// every binding of the shader that a name below gives (Metal keeps bindings an entry never reads)
void bind_batch(r::CommandList& list, const Shader& s, std::span<const BatchBind> binds) {
    for (const r::ShaderBinding& b : s.bindings)
        for (const BatchBind& x : binds)
            if (b.name == x.name) { list.set_parameter_buffer(b.kind, b.slot, x.buffer, x.offset); break; }
}
std::uint32_t next_run(std::uint32_t run) { return run == 0 ? 1 : run == 1 ? 64 : run * 2; }
void dispatch_groups(r::CommandList& list, std::uint32_t groups) { if (groups > 0) list.dispatch(std::min(groups, kGroupsX), (groups + kGroupsX - 1) / kGroupsX, 1); }

// Particles simulate and expand in the world: the renderer's camera and view moved back from its render origin.
Mat4 world_camera(Mat4 m, const schema::Vec3& o) { m.m[12] += o.x; m.m[13] += o.y; m.m[14] += o.z; return m; }
Mat4 world_view(const Mat4& view, const schema::Vec3& o) { return o.x == 0 && o.y == 0 && o.z == 0 ? view : view * Mat4::translation(0.0f - o.x, 0.0f - o.y, 0.0f - o.z); }

// The last frame's linear depth as rows of floats in a buffer: the GPU path's world collision reads it.
struct DepthHistory {
    Tracked buffer;
    std::uint32_t width = 0, height = 0, row = 0;
    Mat4 view_projection, view;
    float tan_half = 1, aspect = 1, ortho_half = 1, far_plane = 1000, near_plane = 0.1f;
    bool orthographic = false, valid = false, wanted = false;
};

// the copy of the opaque linear depth the GPU path collides with in the next frame
void record_depth(DepthHistory& h, renderer::FeatureFrame& f) {
    if (!f.linear_depth.valid()) return;
    r::Device& dev = f.renderer.device();
    const std::uint32_t row_bytes = r::texture_copy_pitch(f.width * 4);
    ensure(dev, h.buffer, static_cast<std::uint64_t>(row_bytes) * f.height, r::BufferUsage::Storage | r::BufferUsage::CopyDest, "vfx-depth-history");
    h.width = f.width; h.height = f.height; h.row = row_bytes / 4;
    h.view = world_view(f.view, f.renderer.render_origin());
    h.view_projection = f.projection * h.view;
    h.orthographic = f.camera.camera.orthographic;
    h.tan_half = std::tan(f.camera.camera.fov * 3.14159265f / 360.0f);
    h.aspect = f.projection.m[0] != 0.0f ? std::abs(f.projection.m[5] / f.projection.m[0]) : 1.0f;  // the projection's, unscaled
    h.ortho_half = f.camera.camera.ortho_size;
    h.far_plane = f.camera.camera.far_plane;
    h.near_plane = f.camera.camera.near_plane;
    h.valid = true;
    const rg::BufferId out = f.graph.import_buffer(h.buffer.buffer, h.buffer.state, "vfx-depth-history");
    rg::PassDesc p;
    p.name = "vfx-depth-history";
    p.reads = {rg::ResourceUse{f.linear_depth, rg::Access::CopySource}};
    p.writes = {rg::ResourceUse{out, rg::Access::CopyDest}};
    p.side_effects = true;
    const rg::TextureId src = f.linear_depth;
    const std::uint32_t w = f.width, hgt = f.height;
    p.execute = [src, out, w, hgt, row_bytes](rg::PassContext& ctx) {
        r::TextureRegion region;
        region.width = w;
        region.height = hgt;
        ctx.list.copy_texture_to_buffer(ctx.texture(src), region, ctx.buffer(out), 0, row_bytes);
    };
    (void)f.graph.add_pass(std::move(p));
    f.graph.export_resource(out, r::ResourceState::ShaderRead);
    h.buffer.state = r::ResourceState::ShaderRead;
}

std::atomic<std::int64_t> g_decal_queue_cpu_ns{0};

// The last frame's opaque colour as rows of texels in a buffer: the VFX graph's scene colour sampler reads it.
struct ColorHistory {
    Tracked buffer;
    std::uint32_t width = 0, height = 0, row = 0;  // row: words a row
    float exposure = 1;                            // the pre-exposure on it
    bool half = true, srgb = false, valid = false, wanted = false, format_told = false;
    std::uint32_t unwanted = 0;  // renderer frames no program asked for it: at 8 the buffer goes
};

// the copy of the full opaque colour the graph programs sample in the next frame
void record_color(ColorHistory& h, renderer::FeatureFrame& f) {
    const rg::TextureId src = f.scene_opaque_full.valid() ? f.scene_opaque_full : f.scene_opaque;
    if (!src.valid()) return;
    const r::TextureDesc& desc = f.graph.texture_desc(src);
    const bool half = desc.format == r::Format::RGBA16Float;
    if (!half && desc.format != r::Format::RGBA8Srgb && desc.format != r::Format::RGBA8Unorm) {
        if (!h.format_told) core::emit(core::Severity::Warning, "vfx", "the opaque colour's format is none the VFX graph's scene colour sampler reads (RGBA16F, RGBA8): it reads black");
        h.format_told = true;
        h.valid = false;
        return;
    }
    r::Device& dev = f.renderer.device();
    const std::uint32_t w = desc.width, hgt = desc.height;
    const std::uint32_t row_bytes = r::texture_copy_pitch(w * (half ? 8u : 4u));
    ensure(dev, h.buffer, static_cast<std::uint64_t>(row_bytes) * hgt, r::BufferUsage::Storage | r::BufferUsage::CopyDest, "vfx-color-history");
    h.exposure = std::max(f.renderer.frame_pre_exposure(), 1e-30f);
    h.width = w; h.height = hgt; h.row = row_bytes / 4; h.half = half; h.srgb = desc.format == r::Format::RGBA8Srgb;
    h.valid = true;
    const rg::BufferId out = f.graph.import_buffer(h.buffer.buffer, h.buffer.state, "vfx-color-history");
    rg::PassDesc p;
    p.name = "vfx-color-history";
    p.reads = {rg::ResourceUse{src, rg::Access::CopySource}};
    p.writes = {rg::ResourceUse{out, rg::Access::CopyDest}};
    p.side_effects = true;
    p.execute = [src, out, w, hgt, row_bytes](rg::PassContext& ctx) {
        r::TextureRegion region;
        region.width = w;
        region.height = hgt;
        ctx.list.copy_texture_to_buffer(ctx.texture(src), region, ctx.buffer(out), 0, row_bytes);
    };
    (void)f.graph.add_pass(std::move(p));
    f.graph.export_resource(out, r::ResourceState::ShaderRead);
    h.buffer.state = r::ResourceState::ShaderRead;
}

class ParticleSource final : public renderer::ProceduralSource {
public:
    void set_compaction(GpuCompaction mode) noexcept { compaction_ = mode; }
    [[nodiscard]] ParticleArenaBytes arena_bytes() const noexcept {
        ParticleArenaBytes b;
        b.records = records_.buffer.buffer.valid() ? records_.buffer.size : 0;
        for (const auto& [camera, a] : arenas_) {
            b.vertices += a.vertices.buffer.valid() ? a.vertices.size : 0;
            b.indices += a.indices.buffer.valid() ? a.indices.size : 0;
        }
        // the capture form: each target's own buffers
        for (const auto& [key, t] : targets_) {
            b.vertices += t.vertices.buffer.valid() ? t.vertices.size : 0;
            b.indices += t.indices.buffer.valid() ? t.indices.size : 0;
        }
        b.color_history = color_.buffer.buffer.valid() ? color_.buffer.size : 0;
        return b;
    }
    // the GPU simulation: not where the expansion runs by vertex capture
    [[nodiscard]] bool simulates() const noexcept { return ready_ && !capture_; }
    // with the GPU simulation: On, or Auto on a hardware device (manual 31, "Drawing")
    [[nodiscard]] bool compacts() const noexcept { return simulates() && (compaction_ == GpuCompaction::On || (compaction_ == GpuCompaction::Auto && !renderer_.device().capabilities().software)); }
    explicit ParticleSource(renderer::Renderer& r) : renderer_(r) {
        precompile_particle_shaders(r.device());
        std::string error;
        capture_ = expands_by_capture(r.device());
        if (capture_ && !r.device().capabilities().vertex_capture) error = "the device neither writes buffers by compute nor captures vertices";
        else if (capture_) ready_ = build(r.device(), "vsExpand", expand_, error) && build(r.device(), "vsExpandMesh", expand_mesh_, error) && build(r.device(), "vsExpandIndices", expand_indices_, error);
        else ready_ = build(r.device(), "csSimulate", simulate_, error) && build(r.device(), "csExpand", expand_, error) && build(r.device(), "csExpandMesh", expand_mesh_, error) &&
                      build(r.device(), "csExpandStrip", expand_strip_, error) && build(r.device(), "csExpandIndices", expand_indices_, error) && build(r.device(), "csCountLive", count_live_, error) && build(r.device(), "csScanLive", scan_live_, error) &&
                      build(r.device(), "csSortDistance", sort_distance_, error) &&
                      build(r.device(), "csSimulateLive", simulate_live_, error) && build(r.device(), "csExpandCompact", expand_compact_, error);
        if (!ready_) core::emit(core::Severity::Error, "vfx", "the particle shaders did not build: " + error);
    }
    ~ParticleSource() override {
        r::Device& dev = renderer_.device();
        for (auto& [k, t] : targets_) release(t);
        for (auto& [k, s] : sims_) release(s);
        for (auto& [k, s] : graph_sims_) release(s);
        for (auto& read : event_reads_) if (read.buffer.valid()) dev.destroy(read.buffer);
        for (auto& read : particle_reads_) dev.destroy(read.buffer);
        for (auto& [h, k] : graph_kernels_) { k->build.wait(); k->simulate.pipeline.release(); k->simulate_live.pipeline.release(); }
        for (auto& [k, a] : arenas_) for (Tracked* b : {&a.vertices, &a.indices, &a.blocks}) if (b->buffer.valid()) dev.destroy(b->buffer);
        if (records_.buffer.buffer.valid()) dev.destroy(records_.buffer.buffer);
        if (records_.old.valid()) dev.destroy(records_.old);
        for (const auto& [b, f] : retired_) dev.destroy(b);
        if (depth_.buffer.buffer.valid()) dev.destroy(depth_.buffer.buffer);
        if (color_.buffer.buffer.valid()) dev.destroy(color_.buffer.buffer);
        for (auto& [k, b] : sample_buffers_) if (b.buffer.valid()) dev.destroy(b.buffer);
        for (Shader* s : {&simulate_, &expand_, &expand_mesh_, &expand_indices_, &expand_strip_, &count_live_, &scan_live_, &sort_distance_, &simulate_live_, &expand_compact_}) s->pipeline.release();
    }

    void begin_frame(renderer::Renderer& rn, ecs::World& world, const renderer::RenderSettings& settings) override;
    void await_assets(renderer::Renderer& rn, ecs::World& world) override;
    bool kernels_ready(ecs::Query& emitters) {
        bool any = false;
        for (ecs::ChunkView& cv : emitters.chunks()) any = any || cv.count != 0;
        if (!any) return true;
        bool ready = true;
        for (const Shader* sh : {&simulate_, &expand_, &expand_mesh_, &expand_indices_, &expand_strip_, &count_live_, &scan_live_, &sort_distance_, &simulate_live_, &expand_compact_})
            if (sh->pipeline.described() && !sh->pipeline.ready_off_frame()) ready = false;
        return ready;
    }
    void collect(renderer::Renderer& rn, const renderer::ProceduralView& view, std::vector<renderer::ProceduralDraw>& out) override;
    void record(renderer::Renderer& rn, const renderer::ProceduralView& view, std::vector<rg::ResourceUse>& reads) override;
    [[nodiscard]] std::uint32_t drawn() const noexcept { return drawn_; }
    System* preview = nullptr;
    [[nodiscard]] bool draws_nothing(ecs::World& world) const override {
        if (preview != nullptr) return false;
        if (drawn_ != 0) return false;
        const System* sys = system_of(world);
        if (sys != nullptr && ((simulates() && !sys->graph_updates().empty()) || (sys->decals_enabled() && sys->decal_count() > 0))) return false;
        for (const ecs::TypeId t : {ecs::type_id<ParticleEmitter>(), ecs::type_id<ParticleEffect>(), ecs::type_id<ParticleRenderer>(), ecs::type_id<TrailRenderer>(), ecs::type_id<ParticleGraph>()})
            if (ecs::Query(world, ecs::QueryDesc{{t}, {}, {}, {}, false}).entity_count() != 0) return false;
        return true;
    }
    [[nodiscard]] bool wants_opaque_depth() const noexcept override { return depth_.wanted; }
    [[nodiscard]] bool wants_scene_depth() const noexcept override { return soft_wanted_; }
    void after_opaques(renderer::FeatureFrame& frame) override { if (depth_.wanted && frame.camera.entity == depth_camera_) record_depth(depth_, frame); }
    [[nodiscard]] bool wants_scene_color() const noexcept override { return color_.wanted; }
    void before_transparents(renderer::FeatureFrame& frame, std::vector<rg::ResourceUse>& reads) override {
        (void)reads;
        if (color_.wanted && frame.camera.entity == depth_camera_) record_color(color_, frame);
    }

private:
    // the mesh a target's mesh_copy holds: its buffers, offsets and counts, so another mesh at the same store index is copied again
    struct MeshCopied {
        r::BufferHandle vertices, indices;
        std::uint64_t vertex_offset = 0, index_offset = 0;
        std::uint32_t vertex_count = 0, index_count = 0;
        r::IndexType index_type = r::IndexType::UInt32;
        bool operator==(const MeshCopied&) const = default;
    };
    struct Target {
        std::uint64_t motion_update = 0;
        std::uint32_t motion_frame = 0;
        std::uint32_t mesh = 0;              // MeshStore entry
        Tracked vertices, indices;           // the capture form's, written by the expansion (indices: mesh particles)
        Tracked mesh_copy;                   // the particle mesh's vertices then indices in a storage buffer: mesh stores hold vertex and index buffers only
        MeshCopied mesh_copied;
        r::BufferHandle quad_indices;        // the quads' index pattern (upload heap)
        std::uint32_t capacity = 0, per = 4, per_indices = 6;
        std::uint32_t source_mesh = 0;
        std::uint32_t used = 0;              // the renderer frame it was last drawn in
        std::uint64_t camera = 0;
        std::uint64_t key = 0;               // its key in targets_: with the camera, the name of its MeshStore entry
        // compute form: its vertices and mesh indices in its camera's arena (units: vertices, indices)
        bool placed = false;
        std::uint64_t vertex_at = 0, vertex_units = 0, index_at = 0, index_units = 0;
    };
    // a camera's buffers of the compute form: every target's vertices and mesh indices, and this frame's compaction blocks
    struct ViewArena {
        Tracked vertices, indices;
        Tracked blocks;                      // per compacted draw: its arguments, then per block of 64 quads its live count or offset and its live mask (vfx_particles.slang, gWords)
        Ranges vertex_ranges, index_ranges;
        std::uint32_t targets = 0;
        std::uint32_t small_frames = 0;      // renderer frames in a row with vertices or indices under a quarter taken
    };
    // the GPU path's records and live words of every emitter, one range each; simulations write them, the expansions read them
    struct RecordArena {
        Tracked buffer;
        Ranges ranges;                       // units of kRecordUnit bytes
        r::BufferHandle old;                 // the buffer before a growth or a shrink, whose ranges the next record copies into `buffer`
        r::ResourceState old_state = r::ResourceState::Common;
        struct Move { std::uint64_t from = 0, to = 0, bytes = 0; };
        std::vector<Move> moves;             // byte ranges of `old` and where they go
        std::uint32_t small_frames = 0;
    };
    static constexpr std::uint64_t kRecordUnit = 256;  // a storage buffer offset every backend binds
    struct StatePage {
        Tracked state;
        std::uint32_t stride = 0, slots = 0, next = 0;
        std::vector<std::uint32_t> free;
    };
    using PageKey = std::pair<std::uint64_t, std::uint32_t>;
    std::map<PageKey, std::vector<std::unique_ptr<StatePage>>> pages_;
    std::map<PageKey, std::uint32_t> instances_;
    struct Sim {
        Tracked state;
        Tracked before_growth;
        StatePage* page = nullptr;
        std::uint32_t slot = 0;
        bool clear = false;
        std::uint64_t records_at = 0, records_units = 0;  // its range in records_ (units)
        std::uint32_t capacity = 0;
        std::uint64_t world_id = 0;
        std::uint64_t simulated = 0;         // the System update it last simulated
        std::uint32_t used = 0;              // the renderer frame it was last collected in
        std::uint64_t curve_key = 0;         // the curves the tables below were sampled from
        std::uint32_t live_first = 0, live = 0;  // the serial window of the update it last simulated
        bool windowed = false;
        bool words = false;                  // its last simulation wrote the live words the compaction counts
        std::vector<float> curves, gradients;
        std::uint64_t program = 0;           // a graph system's: the hash of its generated program
        std::uint32_t generation = 0;        // a graph system's: its ring's (GraphGpuUpdate::generation)
        float color_exposure = 1;            // a graph system's: the exposure its last simulation's records hold their colour in
    };
    // a generated graph program's pipelines, made at its first frame
    struct GraphKernel { Shader simulate, simulate_live; bool ok = false; std::uint32_t used = 0; r::OffFrameBuild build; };  // build last: it ends before what it fills
    GraphKernel* graph_kernel(const graph::GpuProgram& gp, bool* waits = nullptr);  // `waits`: the worker still compiles it
    static void build_graph_kernel(r::Device& dev, const graph::GpuProgram& gp, GraphKernel& k);
    void collect_graph(System& sys, const GraphGpuUpdate& u, const renderer::ProceduralView& view, const renderer::Frustum& frustum, std::uint64_t camera_key, std::vector<renderer::ProceduralDraw>& out);
    void graph_expand(ExpandParams& e, Target& target_view, const renderer::ProceduralView& view, const GraphOutputDraw& look, const scene::Mat4& local_to_world, std::uint32_t quads) const;
    // the one output path of both forms: a target's expanded quads drawn with the output's material and order
    void graph_draw(std::vector<renderer::ProceduralDraw>& out, const Target& t, const GraphOutputDraw& look, std::uint32_t material, std::uint32_t quads, const schema::Vec3& lo, const schema::Vec3& hi, std::uint64_t entity);
    // the output's material, 0xFFFFFFFF while its copy of a named shader graph material has no record: it draws nothing then
    std::uint32_t graph_material(const GraphOutputDraw& look, std::uint64_t output);
    void graph_copy(const GraphOutputDraw& look, std::uint64_t output);
    void graph_copies(System& s);
    // an OutputMesh's mesh: its first level and its radius about its origin, or null when it draws nothing
    const renderer::GpuLod* graph_mesh(const GraphOutputDraw& look, std::uint64_t output, std::uint64_t entity, std::uint32_t window, std::uint32_t& source_mesh, float& radius);
    std::string graph_texture_key(std::uint64_t asset);
    enum class Kind : std::uint8_t { Cpu, Gpu, Strip };
    struct EventTarget {
        ecs::Entity entity;
        std::uint32_t system, generation, slot;
        std::uint64_t offset;
        r::BufferHandle state;
    };
    struct EventRead {
        std::vector<EventTarget> targets;
        const ecs::World* world = nullptr;
        std::uint64_t frame = 0, bytes = 0;
        r::BufferHandle buffer;
    };
    std::vector<EventRead> event_reads_;
    struct ParticleRead {
        r::BufferHandle buffer;
        std::uint64_t frame;
        std::shared_ptr<GpuReadback> result;
    };
    std::vector<ParticleRead> particle_reads_;
    struct Job {
        Kind kind = Kind::Cpu;
        Target* target = nullptr;
        Sim* sim = nullptr;
        std::shared_ptr<GpuReadback> readback;
        bool simulate = false, draw = true, barrier_after = false;
        std::uint32_t count = 0;
        std::vector<Record> records;
        std::vector<GpuVertex> strip;
        std::vector<std::uint32_t> strip_indices;
        ExpandParams expand{};
        SimParams params{};
        std::vector<float> tables;           // the curves' samples, then the gradients' (vfx_particles.slang, gTables)
        bool depth = false;
        const renderer::GpuLod* mesh = nullptr;
        std::size_t draw_entry = SIZE_MAX;   // its entry in collect's out
        std::uint32_t words_at = 0;          // compacted: its first word in the camera's blocks
        // a graph system's: its kernel, its header and inputs, and the float4 of its output's records in the system's range
        GraphKernel* kernel = nullptr;
        ecs::Entity event_entity;
        std::uint32_t event_system = 0;
        std::uint32_t event_vectors = 0, event_slots = 0, event_level = 0;
        GraphFrameData header{};
        std::vector<float> props, sources;
        std::vector<std::uint32_t> handles;
        bool ribbon = false;
        std::uint32_t records_base = 0;
        bool color = false, samples = false;  // binds the colour history; binds gSamples and gColor
        r::BufferHandle sample_buffer;        // a kept gSamples buffer, or none: sample_data goes with the frame
        std::vector<float> sample_data;
    };
    // the jobs of this frame, reused between frames with their buffers
    Job& next_job(Kind kind) {
        if (job_count_ == jobs_.size()) jobs_.emplace_back();
        Job& j = jobs_[job_count_++];
        j.kind = kind; j.target = nullptr; j.sim = nullptr; j.simulate = false; j.draw = true; j.barrier_after = false; j.count = 0; j.depth = false; j.mesh = nullptr; j.words_at = 0; j.draw_entry = SIZE_MAX; j.kernel = nullptr; j.records_base = 0; j.ribbon = false;
        j.color = false; j.samples = false; j.sample_buffer = {};
        j.readback.reset();
        j.records.clear(); j.sample_data.clear(); j.strip.clear(); j.strip_indices.clear(); j.props.clear(); j.sources.clear();
        return j;
    }
    void release(Target& t) {
        r::Device& dev = renderer_.device();
        for (Tracked* b : {&t.vertices, &t.indices, &t.mesh_copy}) if (b->buffer.valid()) { dev.destroy(b->buffer); b->buffer = {}; b->size = 0; }
        t.mesh_copied = {};
        if (t.quad_indices.valid()) { dev.destroy(t.quad_indices); t.quad_indices = {}; }
        if (t.mesh != 0) { renderer_.meshes().release(t.mesh); t.mesh = 0; }
        unplace(t);
        t.capacity = 0;
    }
    void acquire(Sim& s, const graph::GpuProgram& gp) {
        auto& pages = pages_[{gp.hash, gp.capacity}];
        auto found = std::find_if(pages.begin(), pages.end(), [](const auto& page) { return !page->free.empty() || page->next < page->slots; });
        if (found == pages.end()) {
            auto& page = pages.emplace_back(std::make_unique<StatePage>());
            page->stride = std::max(1u, gp.state_vectors());
            const auto limit = std::clamp(524288u / page->stride, 1u, 512u);
            page->slots = std::min(limit, std::max(instances_[{gp.hash, gp.capacity}], pages.size() == 1 ? 1u : 32u));
            ensure(renderer_.device(), page->state, 16ull * page->slots * page->stride, r::BufferUsage::Storage | r::BufferUsage::CopySource, "vfx-graph-state");
            found = pages.end() - 1;
        }
        s.page = found->get();
        s.clear = !s.page->free.empty();
        if (s.clear) {
            s.slot = s.page->free.back();
            s.page->free.pop_back();
        } else s.slot = s.page->next++;
    }
    void release(Sim& s) {
        if (s.page) {
            auto& page = *s.page;
            page.free.push_back(s.slot);
            if (page.free.size() == page.next) {
                renderer_.device().destroy(page.state.buffer);
                auto& pages = pages_.at({s.program, s.capacity});
                std::erase_if(pages, [&](const auto& row) { return row.get() == s.page; });
                if (pages.empty()) pages_.erase({s.program, s.capacity});
            }
            s.page = nullptr;
        }
        if (s.state.buffer.valid()) renderer_.device().destroy(s.state.buffer);
        if (s.before_growth.buffer.valid()) renderer_.device().destroy(s.before_growth.buffer);
        if (s.records_units > 0) records_.ranges.give(s.records_at, s.records_units);
        s.records_units = 0;
    }
    Target& target(std::uint64_t key, std::uint64_t camera) { Target& t = targets_[{key, camera}]; t.used = renderer_.frame_index(); t.camera = camera; t.key = key; return t; }
    // a target's MeshStore name: its key and camera, so two systems' meshes order apart whichever came first
    struct MeshName { char text[64]; };
    static MeshName mesh_name(const char* kind, const Target& t) noexcept {
        MeshName n{};
        std::snprintf(n.text, sizeof n.text, "vfx/%s/%016llx/%016llx", kind, static_cast<unsigned long long>(t.key), static_cast<unsigned long long>(t.camera));
        return n;
    }
    void size_target(Target& t, std::uint32_t capacity, std::uint32_t per, std::uint32_t per_indices, std::uint32_t source_mesh);
    void place(Target& t, std::uint64_t vertices, std::uint64_t indices);
    void unplace(Target& t);
    void point(Target& t);
    void place_records(Sim& s, std::uint64_t bytes);
    void place_samples(Job& j, const GraphGpuUpdate& u);
    void shrink_arenas();
    void record_captures(renderer::Renderer& rn, rg::Graph& g, std::vector<rg::ResourceUse>& reads);
    void drop_retired();
    void record_capture(rg::PassDesc& p, Job& j, Target& t, r::BufferHandle params, r::BufferHandle records, rg::BufferId vertices, rg::BufferId indices);
    void expand_params(Job& j, const renderer::ProceduralView& view, const Modules& m, const scene::Mat4& emitter, std::uint32_t count);
    void gpu_params(Job& j, Sim& sim, const GpuStep& step, std::uint32_t seed, const Modules& m, ecs::World& w, System* sys);
    // the material a renderer names; without one its built-in sprite's (made in begin_frame, the default disc's until then); none
    // (0xFFFFFFFF, nothing draws) while it is read
    std::uint32_t material_of(const schema::AssetRef<MaterialAssetTag>& ref, const ParticleRenderer& rd, bool* sprite = nullptr) {
        const std::uint32_t m = ref.id != 0 ? renderer_.bound_material(ref.id) : 0xFFFFFFFFu;
        if (m != 0xFFFFFFFFu || renderer_.awaits_asset(ref.id)) return m;
        if (sprite != nullptr) *sprite = true;
        auto it = sprites_.find(sprite_material_key(rd));
        const bool own = it != sprites_.end();
        if (!own) it = sprites_.find(sprite_material_key(ParticleRenderer{}));
        if (it == sprites_.end()) return renderer_.materials().default_material();
        if ((own ? rd.soft_distance : ParticleRenderer{}.soft_distance) > 0) soft_wanted_ = true;
        return it->second;
    }
    // An emitter or a graph's output this frame does not draw, once each: its programs are made ahead (manual 15, "What the world holds").
    void name_undrawn(std::uint64_t key, const auto& material) {
        if (!renderer_.world_programs_ahead() || named_.contains(key)) return;
        const bool soft = soft_wanted_;
        const std::uint32_t held = material();
        soft_wanted_ = soft;
        if (held == 0xFFFFFFFFu) return;
        renderer_.world_holds(held, 0);
        if (named_.size() >= kMostNamed) named_.clear();
        named_.insert(key);
    }
    std::uint32_t graph_base_material(const GraphOutputDraw& look, std::uint64_t output) {
        return look.material != 0 ? renderer_.bound_material(look.material) : graph_material(look, output);
    }
    void ensure_sprite(const ParticleRenderer& rd);
    void strip_job(std::vector<renderer::ProceduralDraw>& out, std::uint64_t key, std::uint64_t camera, std::uint32_t material, std::uint32_t layers, const schema::Vec3& lo, const schema::Vec3& hi, std::uint64_t entity, std::uint32_t sorting_layer = 0, std::int16_t order_in_layer = 0, const GraphOutputDraw* look = nullptr);
    void queue_decals(renderer::Renderer& rn, const System* sys);
    void emit_trail(const ParticleTrails& tr, float particle_t, const schema::Vec3& camera, schema::Vec3& lo, schema::Vec3& hi);

    renderer::Renderer& renderer_;
    bool ready_ = false;
    bool capture_ = false;  // the expansion's vs entries through vertex capture, the CPU simulation only
    GpuCompaction compaction_ = GpuCompaction::Auto;
    Shader simulate_, expand_, expand_mesh_, expand_indices_, expand_strip_, count_live_, scan_live_, sort_distance_, simulate_live_, expand_compact_;
    std::map<std::pair<std::uint64_t, std::uint64_t>, Target> targets_;
    std::unordered_map<std::uint64_t, Sim> sims_;
    std::map<std::pair<std::uint64_t, std::uint32_t>, Sim> graph_sims_;  // per entity and graph system
    std::unordered_map<std::uint64_t, std::unique_ptr<GraphKernel>> graph_kernels_;  // per program hash
    std::unordered_set<std::uint64_t> texture_tried_;
    std::unordered_set<std::uint64_t> texture_kind_told_;  // graph textures of another kind than their sampler, told once  // graph textures the binder was asked for once
    std::vector<Job> jobs_;
    CpuRecords cpu_records_;
    std::size_t job_count_ = 0;
    std::map<std::uint64_t, ViewArena> arenas_;  // per camera
    RecordArena records_;
    std::vector<std::pair<r::BufferHandle, std::uint32_t>> retired_;  // replaced buffers a recorded pass may still name, with the renderer frame they left in
    DepthHistory depth_;
    ColorHistory color_;
    // the gSamples buffers of the graph programs: a set list of mesh assets kept while dispatches use it (skinned poses go with the frame)
    struct SampleBuffer { r::BufferHandle buffer; std::vector<std::uint32_t> handles; std::uint32_t used = 0; };
    std::map<std::vector<std::pair<std::uint64_t, std::uint64_t>>, SampleBuffer> sample_buffers_;
    std::unordered_map<std::uint64_t, std::uint32_t> sprites_;  // sprite_material_key -> MaterialStore index
    static constexpr std::size_t kMostNamed = 8192;  // then all are named once more
    std::unordered_set<std::uint64_t> named_;        // name_undrawn's keys
    struct GraphMaterial { std::uint32_t index = 0, base = 0, normal = 0, positive = 0, negative = 0; };  // store index and texture indices
    std::unordered_map<std::uint64_t, GraphMaterial> graph_materials_;   // a graph output's own material by its look's key
    std::unordered_set<std::uint64_t> material_warned_;                  // named output materials not bound, warned once
    // a copy of an output's named shader graph material per output instance, with its ShaderGraphProperty values
    struct GraphCopy {
        std::uint64_t id = 0, material = 0;
        const renderer::GraphMaterialSource* graph = nullptr;  // the named material's graph and version the copy was made from
        std::uint64_t version = 0;
        std::vector<GraphShaderValue> values;
        std::vector<std::string> textures;  // per value: the texture key written, empty while it is not bound
        std::uint32_t used = 0;
    };
    std::unordered_map<std::uint64_t, GraphCopy> graph_copies_;          // by world, entity, system and output (graph_output_key)
    std::set<std::pair<std::uint64_t, std::string>> shader_warned_;      // (material, reference) a value cannot set, warned once
    std::unordered_set<std::uint64_t> mesh_warned_;                      // outputs that name no mesh, warned once
    std::unordered_map<std::uint64_t, std::uint32_t> mesh_unbound_;      // a named mesh not bound: the frame it was first missed, 0 once warned
    std::unordered_set<std::uint64_t> mesh_limit_warned_;                // outputs over the mesh limit, warned once
    std::uint32_t decal_looks_[3] = {0xFFFFFFFFu, 0xFFFFFFFFu, 0xFFFFFFFFu};  // the built-in decal looks' DecalMaterialStore indices
    bool decals_active_ = false;                                 // the last frame queued decals
    bool soft_wanted_ = false;                                   // a sprite of this camera fades into the scene
    std::uint64_t depth_camera_ = 0;  // the frame camera whose depth the GPU path collides with
    std::uint32_t drawn_ = 0;
    struct CameraTrack { double at[3] = {0, 0, 0}; double time = 0; std::uint32_t frame = 0; std::uint64_t moves = 0; schema::Vec3 velocity{}; };
    std::unordered_map<std::uint64_t, CameraTrack> cameras_;  // each view camera's world position at its last frame
    schema::Vec3 camera_velocity_{};                          // the collecting view's camera, world metres a second
    // strip scratch: the points of one trail, then the vertices of one emitter's strips
    std::vector<schema::Vec3> pts_;
    std::vector<float> ws_, widths_, us_;
    std::vector<schema::Color> cs_, colors_;
    std::vector<GpuVertex> verts_;
    std::vector<std::uint32_t> idx_;
    std::vector<std::uint64_t> stale_;
};

void ParticleSource::ensure_sprite(const ParticleRenderer& rd) {
    const std::uint64_t key = sprite_material_key(rd);
    if (sprites_.contains(key)) return;
    char name[40];
    std::snprintf(name, sizeof name, "vfx/sprite/%llx", static_cast<unsigned long long>(key));
    std::uint32_t index = renderer_.materials().find(name);
    if (index == 0xFFFFFFFFu) {
        std::vector<std::string> issues;
        index = renderer::add_material_asset(renderer_.materials(), renderer_.textures(), name, sprite_material(key), &load_sprite, issues);
        for (const std::string& i : issues) core::emit(core::Severity::Warning, "vfx", std::string(name) + ": " + i);
    }
    sprites_[key] = index;
}

// the materials and meshes the world's emitters, trails and graph outputs draw with
void ParticleSource::await_assets(renderer::Renderer& rn, ecs::World& world) {
    if (!ready_ || !rn.awaiting_assets()) return;
    ecs::Query emitters(world, ecs::QueryDesc{{ecs::type_id<ParticleRenderer>()}, {}, {}, {}, false});
    for (ecs::ChunkView& cv : emitters.chunks()) {
        const std::span<const ParticleRenderer> rows = cv.get_read<ParticleRenderer>();
        for (std::uint32_t row = 0; row < cv.count; ++row) {
            if (!cv.enabled(row)) continue;
            (void)rn.await_material(rows[row].material.id);
            (void)rn.await_material(rows[row].trail_material.id);
            if (rows[row].render_mode == ParticleRenderMode::Mesh) (void)rn.await_mesh(rows[row].mesh.id);
        }
    }
    ecs::Query trails(world, ecs::QueryDesc{{ecs::type_id<TrailRenderer>()}, {}, {}, {}, false});
    for (ecs::ChunkView& cv : trails.chunks()) {
        const std::span<const TrailRenderer> rows = cv.get_read<TrailRenderer>();
        for (std::uint32_t row = 0; row < cv.count; ++row) if (cv.enabled(row)) (void)rn.await_material(rows[row].material.id);
    }
    const auto ask = [&](const GraphOutputDraw& look) {
        if (!look.enabled) return;
        (void)rn.await_material(look.material);
        if (look.mesh_output) (void)rn.await_mesh(look.mesh);
    };
    for (System* s : {system_of(world), preview}) {
        if (s == nullptr) continue;
        for (const GraphGpuUpdate& u : s->graph_updates()) for (const GraphOutputDraw& look : u.outputs) ask(look);
        for (const GraphCpuDraw& d : graph_cpu_draws(*s)) ask(d.look);
    }
}

// the world's collision decals into the renderer's queue: a concrete call per decal, the feature's pass only while there are any
void ParticleSource::queue_decals(renderer::Renderer& rn, const System* sys) {
    const std::uint32_t n = sys != nullptr && sys->decals_enabled() ? sys->decal_count() : 0;
    if (n == 0 && !decals_active_) return;
    const std::int64_t start = platform::thread_cpu_ns();
    renderer::QueuedDecalFeature* feature = nullptr;
    for (const std::unique_ptr<renderer::RendererFeature>& f : rn.features()) if (f->name() == renderer::QueuedDecalFeature::kName) feature = static_cast<renderer::QueuedDecalFeature*>(f.get());
    if (feature == nullptr) {
        auto made = std::make_unique<renderer::QueuedDecalFeature>();
        feature = made.get();
        rn.add_feature(std::move(made));
    }
    feature->active = decals_active_ = n > 0;
    std::uint64_t last_id = 0;
    std::uint32_t last_index = 0xFFFFFFFFu;
    for (std::uint32_t i = 0; i < n; ++i) {
        const PooledDecal& d = sys->decal(i);
        std::uint32_t material = 0xFFFFFFFFu;
        if (d.material != 0) {
            if (d.material != last_id) { last_id = d.material; last_index = rn.bound_decal_material(d.material); }
            material = last_index;
        }
        if (material == 0xFFFFFFFFu) {
            const auto look = static_cast<std::size_t>(d.look) < std::size(decal_looks_) ? static_cast<std::size_t>(d.look) : 0u;
            if (decal_looks_[look] == 0xFFFFFFFFu) {
                const std::string key = "vfx/decal/" + std::string(decal_look_name(static_cast<ParticleDecalLook>(look)));
                decal_looks_[look] = rn.decal_materials().find(key);
                std::vector<std::string> issues;
                if (decal_looks_[look] == 0xFFFFFFFFu) decal_looks_[look] = renderer::add_decal_material_asset(rn.decal_materials(), rn.textures(), key, decal_material(static_cast<ParticleDecalLook>(look)), &load_decal, issues);
                for (const std::string& issue : issues) core::emit(core::Severity::Warning, "vfx", key + ": " + issue);
            }
            material = decal_looks_[look];
        }
        rn.queue_decal(renderer::QueuedDecal{d.position, d.normal, d.tangent, d.size + d.grow * d.age, d.depth, d.alpha(), d.draw_distance, material});
    }
    g_decal_queue_cpu_ns.fetch_add(platform::thread_cpu_ns() - start, std::memory_order_relaxed);
}

void unpack_particles(GpuReadback& read, const float* words) {
    read.data.particles.reserve(read.order.size());
    for (const auto& entry : read.order) {
        const float* s = words + entry.slot * 16;
        if (!(s[3] > 0 && s[7] > 0)) continue;
        Particle p;
        p.id = entry.id;
        p.position = {s[0], s[1], s[2]};
        p.remaining = s[3];
        p.velocity = {s[4], s[5], s[6]};
        p.lifetime = s[7];
        p.rotation.z = s[8];
        p.angular_velocity.z = s[9];
        p.size = s[10];
        p.seed = std::bit_cast<std::uint32_t>(s[11]);
        const auto color = std::bit_cast<std::uint32_t>(s[12]);
        const auto channel_value = [color](int shift) { return static_cast<float>((color >> shift) & 255u) / 255.0f; };
        p.color = {renderer::linear_to_srgb(channel_value(0)), renderer::linear_to_srgb(channel_value(8)), renderer::linear_to_srgb(channel_value(16)), channel_value(24)};
        p.animated_velocity = {s[13], s[14], s[15]};
        read.data.particles.push_back(p);
    }
}

// the sprite materials of the emitters without one, before the frame's uploads; the frame's collision decals
void ParticleSource::begin_frame(renderer::Renderer& rn, ecs::World& world, const renderer::RenderSettings& settings) {
    (void)settings;
    if (!ready_) return;
    if (!capture_) shrink_arenas();
    ensure_sprite(ParticleRenderer{});
    System* sys = system_of(world);
    auto& device = renderer_.device();
    std::erase_if(particle_reads_, [&](ParticleRead& read) {
        if (device.frame_index() < read.frame + device.frames_in_flight()) return false;
        if (const auto* words = static_cast<const float*>(device.map(read.buffer))) {
            unpack_particles(*read.result, words);
            device.unmap(read.buffer);
            read.result->ready = true;
        } else {
            read.result->issued = false;
            core::emit(core::Severity::Warning, "vfx", "Particle state readback failed. Keeping the GPU path until a copy succeeds.");
        }
        device.destroy(read.buffer);
        return true;
    });
    for (auto& read : event_reads_) {
        if (read.targets.empty() || device.frame_index() < read.frame + device.frames_in_flight()) continue;
        if (sys && read.world == &world) {
            const auto* data = static_cast<const std::uint32_t*>(device.map(read.buffer));
            if (!data) { read.targets.clear(); continue; }
            for (const auto& target : read.targets) {
                const auto it = graph_sims_.find({target.entity.id(), target.system});
                if (it != graph_sims_.end() && it->second.generation == target.generation && it->second.page && it->second.page->state.buffer == target.state && it->second.slot == target.slot)
                    sys->report_graph_events(target.entity, target.system, data[1], data[2], data[3]);
                data += 4;
            }
            device.unmap(read.buffer);
        }
        read.targets.clear();
    }
    await_assets(rn, world);
    // the shader graph copies of this frame's graph outputs, so their records exist before the first draw
    if (sys != nullptr) graph_copies(*sys);
    if (preview != nullptr) graph_copies(*preview);
    queue_decals(rn, sys);
    std::unique_ptr<ecs::Query> own;
    if (sys == nullptr) own = std::make_unique<ecs::Query>(world, ecs::QueryDesc{{ecs::type_id<ParticleEmitter>()}, {}, {}, {}, false});
    for (ecs::ChunkView& cv : (sys != nullptr ? sys->emitter_query() : *own).chunks())
        for (std::uint32_t row = 0; row < cv.count; ++row) {
            const ParticleRenderer* rd = world.get_read<ParticleRenderer>(cv.entities()[row]);
            if (rd != nullptr && (rd->material.id == 0 || (renderer_.bound_material(rd->material.id) == 0xFFFFFFFFu && !renderer_.awaits_asset(rd->material.id)))) ensure_sprite(*rd);
        }
}

void ParticleSource::size_target(Target& t, std::uint32_t capacity, std::uint32_t per, std::uint32_t per_indices, std::uint32_t source_mesh) {
    if (t.capacity >= capacity && t.per == per && t.per_indices == per_indices && t.source_mesh == source_mesh && t.mesh != 0) return;
    r::Device& dev = renderer_.device();
    std::uint32_t cap = 64;
    while (cap < capacity) cap *= 2;
    if (capture_) ensure(dev, t.vertices, static_cast<std::uint64_t>(cap) * per * sizeof(GpuVertex), r::BufferUsage::Vertex | r::BufferUsage::Storage, "vfx-vertices");
    if (source_mesh == 0) {
        std::vector<std::uint32_t> idx(static_cast<std::size_t>(cap) * 6);
        for (std::uint32_t p = 0; p < cap; ++p) {
            const std::uint32_t b = p * 4;
            const std::uint32_t q[6] = {b, b + 1, b + 2, b, b + 2, b + 3};
            std::memcpy(&idx[static_cast<std::size_t>(p) * 6], q, sizeof q);
        }
        if (t.quad_indices.valid()) dev.destroy(t.quad_indices);
        r::BufferDesc d;
        d.size = idx.size() * 4;
        d.usage = r::BufferUsage::Index;
        d.name = "vfx-quad-indices";
        t.quad_indices = r::create_drawn_buffer(dev, d, std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t*>(idx.data()), idx.size() * 4));
    } else if (capture_) {
        ensure(dev, t.indices, static_cast<std::uint64_t>(cap) * per_indices * 4, r::BufferUsage::Index | r::BufferUsage::Storage, "vfx-mesh-indices");
    }
    t.capacity = cap;
    t.per = per;
    t.per_indices = per_indices;
    t.source_mesh = source_mesh;
    if (!capture_) {
        place(t, static_cast<std::uint64_t>(cap) * per, source_mesh != 0 ? static_cast<std::uint64_t>(cap) * per_indices : 0);
        return;
    }
    t.mesh = renderer_.meshes().set_procedural(t.mesh, mesh_name("particles", t).text, t.vertices.buffer, cap * per, source_mesh == 0 ? t.quad_indices : t.indices.buffer, cap * per_indices);
}

// a target's ranges in its camera's arena; when they do not fit, a new buffer holds what the camera's targets take and a quarter more, packed in their order
void ParticleSource::place(Target& t, std::uint64_t vertices, std::uint64_t indices) {
    r::Device& dev = renderer_.device();
    ViewArena& a = arenas_[t.camera];
    if (t.placed) {
        a.vertex_ranges.give(t.vertex_at, t.vertex_units);
        if (t.index_units > 0) a.index_ranges.give(t.index_at, t.index_units);
    } else {
        ++a.targets;
    }
    t.placed = true;
    bool grown = false;
    const auto fit = [&](Ranges& ranges, Tracked& buffer, std::uint64_t units, std::uint64_t unit_bytes, std::uint32_t usage, std::string_view name, std::uint64_t& at, auto at_of, auto units_of) {
        if (units == 0) { at = 0; return; }
        if (ranges.take(units, at)) return;
        const std::uint64_t taken = ranges.taken() + units;
        const std::uint64_t size = std::max<std::uint64_t>(taken + taken / 4, 4096);
        const bool first = !buffer.buffer.valid();  // a first use is a named create with data, as every first-use upload in play
        if (!first) retired_.emplace_back(buffer.buffer, renderer_.frame_index());  // a recorded pass of the frame may still name it
        buffer = {};
        ensure(dev, buffer, size * unit_bytes, usage, name, first);
        // the frame's expansion rewrites every range, so the others move without a copy
        std::vector<Target*> others;
        for (auto& [key, other] : targets_) if (other.placed && other.camera == t.camera && &other != &t && units_of(other) > 0) others.push_back(&other);
        std::sort(others.begin(), others.end(), [&](Target* x, Target* y) { return at_of(*x) < at_of(*y); });
        ranges = {};
        ranges.grow(size);
        for (Target* o : others) (void)ranges.take(units_of(*o), at_of(*o));
        (void)ranges.take(units, at);
        grown = true;
    };
    fit(a.vertex_ranges, a.vertices, vertices, sizeof(GpuVertex), r::BufferUsage::Vertex | r::BufferUsage::Storage, "vfx-vertices", t.vertex_at,
        [](Target& x) -> std::uint64_t& { return x.vertex_at; }, [](const Target& x) { return x.vertex_units; });
    fit(a.index_ranges, a.indices, indices, 4, r::BufferUsage::Index | r::BufferUsage::Storage, "vfx-mesh-indices", t.index_at,
        [](Target& x) -> std::uint64_t& { return x.index_at; }, [](const Target& x) { return x.index_units; });
    t.vertex_units = vertices;
    t.index_units = indices;
    if (!grown) { point(t); return; }
    for (auto& [key, other] : targets_) if (other.placed && other.camera == t.camera) point(other);
}

void ParticleSource::unplace(Target& t) {
    if (!t.placed) return;
    t.placed = false;
    const auto it = arenas_.find(t.camera);
    if (it == arenas_.end()) return;
    ViewArena& a = it->second;
    a.vertex_ranges.give(t.vertex_at, t.vertex_units);
    if (t.index_units > 0) a.index_ranges.give(t.index_at, t.index_units);
    t.vertex_units = t.index_units = 0;
    if (--a.targets > 0) return;
    for (Tracked* b : {&a.vertices, &a.indices, &a.blocks}) if (b->buffer.valid()) renderer_.device().destroy(b->buffer);
    arenas_.erase(it);
}

// the target's MeshStore entry: its ranges of the camera's arena
void ParticleSource::point(Target& t) {
    const ViewArena& a = arenas_[t.camera];
    const bool meshed = t.source_mesh != 0;
    t.mesh = renderer_.meshes().set_procedural(t.mesh, mesh_name("particles", t).text, a.vertices.buffer, t.capacity * t.per, meshed ? a.indices.buffer : t.quad_indices, t.capacity * t.per_indices,
                                               t.vertex_at * sizeof(GpuVertex), meshed ? t.index_at * 4 : 0);
}

// a graph system's gSamples: its sets back to back, kept by their keys and versions, or with the frame when a skinned pose is among them;
// each word the update names takes its set's first row plus one
void ParticleSource::place_samples(Job& j, const GraphGpuUpdate& u) {
    std::vector<std::pair<std::uint64_t, std::uint64_t>> key;
    bool per_frame = false;
    for (const GraphSampleSet& set : u.sample_sets) { key.emplace_back(set.key, set.version); per_frame = per_frame || set.per_frame; }
    std::vector<std::uint32_t> handles;
    const auto pack = [&](std::vector<float>& out) {
        for (const GraphSampleSet& set : u.sample_sets) {
            handles.push_back(static_cast<std::uint32_t>(out.size() / 4) + 1u);
            if (set.data != nullptr) out.insert(out.end(), set.data->begin(), set.data->end());
            else out.insert(out.end(), 4, 0.0f);
        }
    };
    if (per_frame) {
        pack(j.sample_data);
    } else {
        SampleBuffer& b = sample_buffers_[key];
        if (!b.buffer.valid()) {
            std::vector<float> data;
            pack(data);
            r::BufferDesc d;
            d.size = std::max<std::uint64_t>(data.size() * 4, 16);
            d.usage = r::BufferUsage::Storage;
            d.memory = r::MemoryKind::Device;
            d.name = "vfx-graph-samples";
            std::vector<std::uint8_t> bytes(static_cast<std::size_t>(d.size), 0);
            std::memcpy(bytes.data(), data.data(), data.size() * 4);
            b.buffer = renderer_.device().create_buffer(d, bytes);
            b.handles = handles;
        }
        b.used = renderer_.frame_index();
        // a buffer the device did not make: every handle reads none, and the next version of the sets asks again
        if (!b.buffer.valid()) handles.assign(handles.size(), 0u);
        else handles = b.handles;
        j.sample_buffer = b.buffer;
    }
    for (const auto& [word, set] : u.samples)
        if (word < j.props.size() && set < handles.size()) j.props[word] = std::bit_cast<float>(handles[set]);
}

// a GPU emitter's range of the records; a growth keeps every range in place, and the next record copies the old buffer into the new one
void ParticleSource::place_records(Sim& s, std::uint64_t bytes) {
    const std::uint64_t units = (bytes + kRecordUnit - 1) / kRecordUnit;
    if (s.records_units >= units) return;
    if (s.records_units > 0) records_.ranges.give(s.records_at, s.records_units);
    s.records_units = units;
    if (records_.ranges.take(units, s.records_at)) return;
    r::Device& dev = renderer_.device();
    const std::uint64_t size = std::max<std::uint64_t>(std::max<std::uint64_t>(records_.ranges.size() * 2, records_.ranges.size() + units), 64);
    const bool first = !records_.buffer.buffer.valid();
    if (!first) {
        if (records_.old.valid()) {
            dev.destroy(records_.buffer.buffer);  // not yet written: the moves still read `old`, every range where they put it
        } else {
            records_.old = records_.buffer.buffer;
            records_.old_state = records_.buffer.state;
            records_.moves = {RecordArena::Move{0, 0, records_.buffer.size}};
        }
    }
    records_.buffer = {};
    ensure(dev, records_.buffer, size * kRecordUnit, r::BufferUsage::Storage | r::BufferUsage::CopySource | r::BufferUsage::CopyDest, "vfx-gpu-records", first);
    records_.ranges.grow(size);
    (void)records_.ranges.take(units, s.records_at);
}

// Packs the arenas that stayed under a quarter taken; the next record copies the records, expansions rewrite vertices and indices.
void ParticleSource::shrink_arenas() {
    r::Device& dev = renderer_.device();
    const std::uint32_t frame = renderer_.frame_index();
    const auto counted = [](std::uint32_t& frames, bool under) { frames = under ? frames + 1 : 0; return frames >= kShrinkFrames; };
    if (records_.buffer.buffer.valid() && !records_.old.valid() && counted(records_.small_frames, wants_shrink(records_.ranges, 64))) {
        records_.small_frames = 0;
        const std::uint64_t size = shrunk_size(records_.ranges, 64);
        std::vector<std::pair<std::uint64_t, Sim*>> placed;
        for (auto& [id, sim] : sims_) if (sim.records_units > 0) placed.emplace_back(sim.records_at, &sim);
        for (auto& [id, sim] : graph_sims_) if (sim.records_units > 0) placed.emplace_back(sim.records_at, &sim);
        std::sort(placed.begin(), placed.end(), [](const auto& a, const auto& b) { return a.first < b.first; });
        if (size == 0) {
            retired_.emplace_back(records_.buffer.buffer, frame);
            records_ = {};
        } else {
            records_.old = records_.buffer.buffer;
            records_.old_state = records_.buffer.state;
            records_.moves.clear();
            records_.ranges = {};
            records_.ranges.grow(size);
            for (const auto& [from, sim] : placed) {
                (void)records_.ranges.take(sim->records_units, sim->records_at);
                if (sim->windowed) records_.moves.push_back(RecordArena::Move{from * kRecordUnit, sim->records_at * kRecordUnit, sim->records_units * kRecordUnit});
            }
            records_.buffer = {};
            ensure(dev, records_.buffer, size * kRecordUnit, r::BufferUsage::Storage | r::BufferUsage::CopySource | r::BufferUsage::CopyDest, "vfx-gpu-records", false);
        }
    }
    for (auto& [camera, a] : arenas_) {
        const bool under = (a.vertices.buffer.valid() && wants_shrink(a.vertex_ranges, 4096)) || (a.indices.buffer.valid() && wants_shrink(a.index_ranges, 4096));
        if (!counted(a.small_frames, under)) continue;
        a.small_frames = 0;
        std::vector<Target*> placed;
        for (auto& [key, t] : targets_) if (t.placed && t.camera == camera) placed.push_back(&t);
        const auto repack = [&](Ranges& ranges, Tracked& buffer, std::uint64_t unit_bytes, std::uint32_t usage, std::string_view name, auto at_of, auto units_of) {
            if (!buffer.buffer.valid() || !wants_shrink(ranges, 4096)) return;
            const std::uint64_t size = shrunk_size(ranges, 4096);
            retired_.emplace_back(buffer.buffer, frame);
            buffer = {};
            ranges = {};
            if (size == 0) return;
            ensure(dev, buffer, size * unit_bytes, usage, name, false);
            ranges.grow(size);
            std::sort(placed.begin(), placed.end(), [&](Target* x, Target* y) { return at_of(*x) < at_of(*y); });
            for (Target* t : placed) if (units_of(*t) > 0) (void)ranges.take(units_of(*t), at_of(*t));
        };
        repack(a.vertex_ranges, a.vertices, sizeof(GpuVertex), r::BufferUsage::Vertex | r::BufferUsage::Storage, "vfx-vertices", [](Target& t) -> std::uint64_t& { return t.vertex_at; },
               [](const Target& t) { return t.vertex_units; });
        repack(a.index_ranges, a.indices, 4, r::BufferUsage::Index | r::BufferUsage::Storage, "vfx-mesh-indices", [](Target& t) -> std::uint64_t& { return t.index_at; },
               [](const Target& t) { return t.index_units; });
        for (Target* t : placed) point(*t);
    }
}

void ParticleSource::expand_params(Job& j, const renderer::ProceduralView& view, const Modules& m, const scene::Mat4& emitter, std::uint32_t count) {
    ExpandParams& e = j.expand;
    const Mat4& cam = view.camera.world;
    put(e.right, normalize(schema::Vec3{cam.m[0], cam.m[1], cam.m[2]}), 0);
    put(e.up, normalize(schema::Vec3{cam.m[4], cam.m[5], cam.m[6]}), 0);
    put(e.forward, normalize(schema::Vec3{-cam.m[8], -cam.m[9], -cam.m[10]}), 0);
    put(e.camera, {cam.m[12], cam.m[13], cam.m[14]}, 0);
    put(e.origin, renderer_.render_origin(), 0);
    const schema::Quat q = rotation_of(emitter);
    e.local_rot[0] = q.x; e.local_rot[1] = q.y; e.local_rot[2] = q.z; e.local_rot[3] = q.w;
    const ParticleRenderer rd = m.renderer != nullptr ? *m.renderer : ParticleRenderer{};
    put(e.pivot_mode, rd.pivot, static_cast<float>(rd.render_mode));
    e.stretch[0] = rd.length_scale; e.stretch[1] = rd.velocity_scale; e.stretch[2] = rd.camera_velocity_scale; e.stretch[3] = static_cast<float>(rd.alignment);
    e.sizes[0] = rd.min_particle_size;
    e.sizes[1] = rd.max_particle_size > 0 ? rd.max_particle_size : 1e30f;
    e.sizes[2] = view.camera.camera.orthographic ? view.camera.camera.ortho_size : std::tan(view.camera.camera.fov * 3.14159265f / 360.0f);
    e.sizes[3] = view.camera.camera.orthographic ? 1.0f : 0.0f;
    const bool sheet = Modules::on(m.sheet);
    e.sheet[0] = sheet ? static_cast<float>(std::max(1u, m.sheet->tiles_x)) : 1; e.sheet[1] = sheet ? static_cast<float>(std::max(1u, m.sheet->tiles_y)) : 1; e.sheet[2] = sheet ? 1.0f : 0.0f; e.sheet[3] = 0;
    e.counts[0] = count;
    e.counts[1] = j.mesh != nullptr ? j.mesh->vertex_count : 4;
    e.counts[2] = rd.allow_roll ? 1u : 0u;
    e.counts[3] = j.mesh != nullptr ? j.mesh->index_count : 6;
    e.ring[0] = 0; e.ring[1] = count; e.ring[2] = 0; e.ring[3] = 0;
    put(e.camera_velocity, camera_velocity_, 0);
}

void ParticleSource::strip_job(std::vector<renderer::ProceduralDraw>& out, std::uint64_t key, std::uint64_t camera, std::uint32_t material, std::uint32_t layers, const schema::Vec3& lo, const schema::Vec3& hi, std::uint64_t entity, std::uint32_t sorting_layer, std::int16_t order_in_layer, const GraphOutputDraw* look) {
    if (idx_.empty()) return;
    Job& j = next_job(Kind::Strip);
    j.target = &target(key, camera);
    j.strip.assign(verts_.begin(), verts_.end());
    j.strip_indices.assign(idx_.begin(), idx_.end());
    // the strip's buffers are this frame's: uploaded now, an entry pointing at them
    const r::BufferHandle vb = renderer_.upload_frame_buffer(std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t*>(j.strip.data()), j.strip.size() * sizeof(GpuVertex)), r::BufferUsage::Vertex, "vfx-trail-vertices");
    const r::BufferHandle ib = renderer_.upload_frame_buffer(std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t*>(j.strip_indices.data()), j.strip_indices.size() * 4), r::BufferUsage::Index, "vfx-trail-indices");
    Target& t = *j.target;
    t.mesh = renderer_.meshes().set_procedural(t.mesh, mesh_name("trail", t).text, vb, static_cast<std::uint32_t>(j.strip.size()), ib, static_cast<std::uint32_t>(j.strip_indices.size()));
    if (look) {
        graph_draw(out, t, *look, material, static_cast<std::uint32_t>(j.strip_indices.size() / 6), lo, hi, entity);
        return;
    }
    out.push_back(renderer::ProceduralDraw{t.mesh, material, static_cast<std::uint32_t>(j.strip_indices.size()), lo, hi, 0, layers, entity, true});
    out.back().sorting_layer = sorting_layer;
    out.back().order_in_layer = order_in_layer;
}

// a camera-facing ribbon through points (world): two vertices per point relative to the render origin, u along the length
void ribbon(const std::vector<schema::Vec3>& pts, const std::vector<float>& widths, const std::vector<schema::Color>& colors, const std::vector<float>& us, const schema::Vec3& camera,
            const schema::Vec3& origin, std::vector<GpuVertex>& v, std::vector<std::uint32_t>& idx, schema::Vec3& lo, schema::Vec3& hi) {
    const std::size_t n = pts.size();
    if (n < 2) return;
    const auto base = static_cast<std::uint32_t>(v.size());
    for (std::size_t i = 0; i < n; ++i) {
        const schema::Vec3 a = pts[i == 0 ? 0 : i - 1], b = pts[i + 1 < n ? i + 1 : n - 1];
        schema::Vec3 tangent = normalize(b - a);
        const schema::Vec3 to_cam = normalize(camera - pts[i]);
        schema::Vec3 side = normalize(cross(tangent, to_cam));
        if (length(side) == 0) side = {1, 0, 0};
        const float hw = widths[i] * 0.5f;
        const std::uint32_t col = pack(colors[i]);
        // the width is added after the origin is taken off: a world float would round it at the world position
        const schema::Vec3 at = pts[i] - origin;
        for (int s = 0; s < 2; ++s) {
            const schema::Vec3 offset = side * (s == 0 ? -hw : hw);
            const schema::Vec3 r = at + offset, p = pts[i] + offset;
            GpuVertex gv{};
            gv.px = r.x; gv.py = r.y; gv.pz = r.z;
            gv.nx = to_cam.x; gv.ny = to_cam.y; gv.nz = to_cam.z;
            gv.tx = tangent.x; gv.ty = tangent.y; gv.tz = tangent.z; gv.tw = 1;
            gv.u0 = us[i]; gv.v0 = s == 0 ? 1.0f : 0.0f;
            gv.u1 = gv.u0; gv.v1 = gv.v0;
            gv.color = col;
            v.push_back(gv);
            lo = {std::min(lo.x, p.x), std::min(lo.y, p.y), std::min(lo.z, p.z)};
            hi = {std::max(hi.x, p.x), std::max(hi.y, p.y), std::max(hi.z, p.z)};
        }
        if (i + 1 < n) {
            const std::uint32_t k = base + static_cast<std::uint32_t>(i) * 2;
            const std::uint32_t q[6] = {k, k + 1, k + 2, k + 1, k + 3, k + 2};
            idx.insert(idx.end(), q, q + 6);
        }
    }
}

void trail_us(const std::vector<schema::Vec3>& pts, ParticleTrailTexture mode, float width, std::vector<float>& us) {
    us.assign(pts.size(), 0.0f);
    float total = 0;
    for (std::size_t i = 1; i < pts.size(); ++i) total += length(pts[i] - pts[i - 1]);
    float run = 0;
    for (std::size_t i = 0; i < pts.size(); ++i) {
        if (i > 0) run += length(pts[i] - pts[i - 1]);
        switch (mode) {
            case ParticleTrailTexture::Stretch: us[i] = total > 0 ? run / total : 0; break;
            case ParticleTrailTexture::Tile: us[i] = width > 0 ? run / width : run; break;
            case ParticleTrailTexture::DistributePerSegment: us[i] = pts.size() > 1 ? static_cast<float>(i) / static_cast<float>(pts.size() - 1) : 0; break;
            case ParticleTrailTexture::RepeatPerSegment: us[i] = static_cast<float>(i); break;
        }
    }
}

std::atomic<std::int64_t> g_collect_ns{0}, g_collect_cpu_ns{0};
struct CollectTimer {
    std::int64_t start = platform::monotonic_ns(), cpu_start = platform::thread_cpu_ns();
    ~CollectTimer() {
        g_collect_ns.fetch_add(platform::monotonic_ns() - start, std::memory_order_relaxed);
        g_collect_cpu_ns.fetch_add(platform::thread_cpu_ns() - cpu_start, std::memory_order_relaxed);
    }
};

// pts_, ws_ and cs_ as one trail of the emitter's strips
void ParticleSource::emit_trail(const ParticleTrails& tr, float particle_t, const schema::Vec3& camera, schema::Vec3& lo, schema::Vec3& hi) {
    const std::size_t n = pts_.size();
    widths_.resize(n);
    colors_.resize(n);
    for (std::size_t i = 0; i < n; ++i) {
        const float along = n > 1 ? 1.0f - static_cast<float>(i) / static_cast<float>(n - 1) : 0.0f;  // 0 at the head
        widths_[i] = evaluate(tr.width_over_trail, along, 0.5f) * (tr.size_affects_width ? ws_[i] : 1.0f);
        schema::Color c = tr.inherit_particle_color ? cs_[i] : schema::Color{1, 1, 1, 1};
        c = mul(c, evaluate(tr.color_over_lifetime, particle_t, 0.5f));
        c = mul(c, evaluate(tr.color_over_trail, along, 0.5f));
        colors_[i] = linear_color(c);
    }
    trail_us(pts_, tr.texture_mode, widths_.empty() ? 1.0f : widths_.back(), us_);
    ribbon(pts_, widths_, colors_, us_, camera, renderer_.render_origin(), verts_, idx_, lo, hi);
}

// the GPU path's parameters for one System update; the curve tables are sampled again only when the curves change
void ParticleSource::gpu_params(Job& j, Sim& sim, const GpuStep& step, std::uint32_t seed, const Modules& m, ecs::World& w, System* sys) {
    SimParams& p = j.params;
    p = SimParams{};
    const Frame& f = step.frame;
    put(p.previous, {f.previous.m[12], f.previous.m[13], f.previous.m[14]}, 0);
    const bool world = m.main->simulation_space == ParticleSpace::World;
    const scene::Mat4 to_world = simulation_to_world(*m.main, f);
    std::memcpy(p.emitter, (world ? f.emitter : to_world).m, 64);
    const schema::Quat inv{-rotation_of(to_world).x, -rotation_of(to_world).y, -rotation_of(to_world).z, rotation_of(to_world).w};
    put(p.gravity_dt, world ? f.gravity : rotate(inv, f.gravity), step.dt);
    const float tn = step.system_t;
    p.lifetime_speed[0] = evaluate(m.main->start_lifetime, tn, 0); p.lifetime_speed[1] = evaluate(m.main->start_lifetime, tn, 1);
    p.lifetime_speed[2] = evaluate(m.main->start_speed, tn, 0); p.lifetime_speed[3] = evaluate(m.main->start_speed, tn, 1);
    p.size_rotation[0] = evaluate(m.main->start_size, tn, 0); p.size_rotation[1] = evaluate(m.main->start_size, tn, 1);
    p.size_rotation[2] = evaluate(m.main->start_rotation, tn, 0); p.size_rotation[3] = evaluate(m.main->start_rotation, tn, 1);
    const schema::Color c0 = linear_color(evaluate(m.main->start_color, tn, 0)), c1 = linear_color(evaluate(m.main->start_color, tn, 1));
    p.color_min[0] = c0.r; p.color_min[1] = c0.g; p.color_min[2] = c0.b; p.color_min[3] = c0.a;
    p.color_max[0] = c1.r; p.color_max[1] = c1.g; p.color_max[2] = c1.b; p.color_max[3] = c1.a;
    if (Modules::on(m.shape)) {
        const ParticleShape& s = *m.shape;
        scene::Mat4 sm = scene::Mat4::trs(s.position, euler_degrees(s.rotation), s.scale);
        // ScalingMode Shape: the emitter's scale shapes the emission, as on the CPU path
        if (m.main->scaling_mode == ParticleScaling::Shape && !world) sm = scene::Mat4::trs({}, schema::Quat{}, scale_of(m.main->simulation_space == ParticleSpace::Custom ? f.custom : f.emitter)) * sm;
        std::memcpy(p.shape_m, sm.m, 64);
        const schema::Quat sq = euler_degrees(s.rotation);
        p.shape_rot[0] = sq.x; p.shape_rot[1] = sq.y; p.shape_rot[2] = sq.z; p.shape_rot[3] = sq.w;
        p.shape0[0] = static_cast<float>(s.kind); p.shape0[1] = s.radius; p.shape0[2] = s.radius_thickness; p.shape0[3] = std::clamp(s.angle, 0.0f, 90.0f) * 3.14159265f / 180.0f;
        p.shape1[0] = s.length; p.shape1[1] = s.arc * 3.14159265f / 180.0f; p.shape1[2] = static_cast<float>(s.arc_mode); p.shape1[3] = s.arc_spread;
        p.shape2[0] = s.arc_speed; p.shape2[1] = s.donut_radius; p.shape2[2] = s.randomize_direction; p.shape2[3] = s.spherize_direction;
        p.shape3[0] = s.randomize_position; p.shape3[1] = 1;
        put(p.box, s.box_thickness, 0);
    } else {
        const scene::Mat4 id;
        std::memcpy(p.shape_m, id.m, 64);
        p.shape_rot[3] = 1;
    }
    p.shape3[2] = m.main->flip_rotation;
    p.shape3[3] = size_scale(*m.main, f);
    p.counts[0] = step.capacity; p.counts[1] = step.first_serial; p.counts[2] = step.spawn; p.counts[3] = seed;
    // the curves the modules use, by table slot; sampled below when they changed
    std::array<std::pair<const ParticleCurve*, std::uint32_t>, kGpuCurves> curves{};
    std::array<std::pair<const ParticleGradient*, std::uint32_t>, 2> gradients{};
    std::size_t nc = 0, ng = 0;
    auto curve = [&](const ParticleCurve& c, std::uint32_t slot) { curves[nc++] = {&c, slot}; };
    auto gradient = [&](const ParticleGradient& g, std::uint32_t slot) { gradients[ng++] = {&g, slot}; };
    std::uint32_t mods = 0;
    curve(m.main->gravity_modifier, cGravity);
    if (Modules::on(m.velocity)) {
        mods |= kMVelocity | (m.velocity->world_space ? kMVelocityWorld : 0u);
        curve(m.velocity->x, cVelX); curve(m.velocity->y, cVelY); curve(m.velocity->z, cVelZ); curve(m.velocity->speed_modifier, cSpeedMod);
    }
    if (Modules::on(m.limit)) {
        mods |= kMLimit;
        curve(m.limit->limit, cLimit); curve(m.limit->drag, cDrag);
        p.limit[0] = m.limit->dampen; p.limit[1] = m.limit->multiply_drag_by_size ? 1.0f : 0.0f; p.limit[2] = m.limit->multiply_drag_by_velocity ? 1.0f : 0.0f;
    }
    if (Modules::on(m.force)) {
        mods |= kMForce | (m.force->world_space ? kMForceWorld : 0u);
        curve(m.force->x, cForceX); curve(m.force->y, cForceY); curve(m.force->z, cForceZ);
    }
    if (Modules::on(m.color)) { mods |= kMColor; gradient(m.color->color, 0); }
    if (Modules::on(m.color_speed)) { mods |= kMColorSpeed; gradient(m.color_speed->color, 1); p.speed_ranges[0] = m.color_speed->range.x; p.speed_ranges[1] = m.color_speed->range.y; }
    if (Modules::on(m.size)) { mods |= kMSize; curve(m.size->x, cSize); }
    if (Modules::on(m.size_speed)) { mods |= kMSizeSpeed; curve(m.size_speed->x, cSizeSpeed); p.speed_ranges[2] = m.size_speed->range.x; p.speed_ranges[3] = m.size_speed->range.y; }
    if (Modules::on(m.rotation)) { mods |= kMRotation; curve(m.rotation->z, cRotation); }
    if (Modules::on(m.rotation_speed)) { mods |= kMRotationSpeed; curve(m.rotation_speed->z, cRotationSpeed); p.speed_ranges2[0] = m.rotation_speed->range.x; p.speed_ranges2[1] = m.rotation_speed->range.y; }
    if (Modules::on(m.noise)) {
        mods |= kMNoise;
        curve(m.noise->strength, cNoiseStrength); curve(m.noise->position_amount, cNoisePosition);
        curve(m.noise->rotation_amount, cNoiseRotation); curve(m.noise->size_amount, cNoiseSize); curve(m.noise->scroll_speed, cNoiseScroll);
        p.noise[0] = m.noise->frequency; p.noise[1] = static_cast<float>(m.noise->octaves); p.noise[2] = m.noise->octave_multiplier; p.noise[3] = m.noise->octave_scale;
        p.noise2[0] = m.noise->damping ? 1.0f : 0.0f;
    }
    if (Modules::on(m.collision)) {
        mods |= kMCollision;
        const ParticleCollision& c = *m.collision;
        p.collision[0] = c.radius_scale; p.collision[1] = c.min_kill_speed; p.collision[2] = c.max_kill_speed; p.collision[3] = c.depth_thickness;
        p.collision2[0] = evaluate(c.dampen, tn, 0.5f); p.collision2[1] = evaluate(c.bounce, tn, 0.5f); p.collision2[2] = evaluate(c.lifetime_loss, tn, 0.5f);
        std::uint32_t n = 0;
        for (const schema::EntityRef ref : c.planes) {
            const ecs::Entity pe = ecs::Entity::from_id(ref.id);
            if (!w.alive(pe) || n >= 4) continue;
            const scene::Mat4 pm = sys != nullptr ? sys->frame_of(pe, 0).emitter : scene::Mat4{};
            const schema::Vec3 nrm = normalize(schema::Vec3{pm.m[4], pm.m[5], pm.m[6]});
            put(&p.planes[n * 4], nrm, -dot(nrm, schema::Vec3{pm.m[12], pm.m[13], pm.m[14]}));
            ++n;
        }
        p.flags[2] = n;
        if (c.kind == ParticleCollisionKind::World) {
            depth_.wanted = true;
            if (depth_.valid) {
                mods |= kMDepth;
                j.depth = true;
                std::memcpy(p.depth_vp, depth_.view_projection.m, 64);
                std::memcpy(p.depth_view, depth_.view.m, 64);
                p.depth_info[0] = static_cast<float>(depth_.width); p.depth_info[1] = static_cast<float>(depth_.height); p.depth_info[2] = depth_.tan_half; p.depth_info[3] = depth_.aspect;
                p.depth_info2[0] = depth_.ortho_half; p.depth_info2[1] = depth_.orthographic ? 1.0f : 0.0f;
                p.flags[3] = depth_.row;
            }
        }
    }
    if (Modules::on(m.sheet)) {
        mods |= kMSheet;
        const ParticleTextureSheet& s = *m.sheet;
        curve(s.frame_over_time, cSheetFrame);
        p.sheet[0] = static_cast<float>(std::max(1u, s.tiles_x)); p.sheet[1] = static_cast<float>(std::max(1u, s.tiles_y)); p.sheet[2] = s.cycle_count; p.sheet[3] = static_cast<float>(s.time_mode);
        p.sheet2[0] = s.fps; p.sheet2[1] = s.speed_range.x; p.sheet2[2] = s.speed_range.y; p.sheet2[3] = s.animation == ParticleSheetAnimation::SingleRow ? 1.0f : 0.0f;
        p.sheet3[0] = static_cast<float>(s.row_index); p.sheet3[1] = s.row_mode == ParticleSheetRowMode::Random ? 1.0f : 0.0f;
        p.sheet3[2] = evaluate(s.start_frame, 0, 0); p.sheet3[3] = evaluate(s.start_frame, 0, 1);
        p.box[3] = s.flip_u;
    }
    if (world && step.shifted) {
        mods |= kMShift;
        // rows of the floating origin's move: xyz turn, w offset
        for (int r = 0; r < 3; ++r)
            for (int c = 0; c < 4; ++c) p.shift[r * 4 + c] = step.shift.m[c * 4 + r];
    }
    p.flags[0] = mods;
    p.flags[1] = world ? 1u : 0u;
    renderer::shader_clock_split(step.elapsed, p.clock);
    std::uint64_t key = core::xxh64(&mods, sizeof mods, 0x5f1u);
    for (std::size_t k = 0; k < nc; ++k) { key = core::xxh64(curves[k].first, sizeof(ParticleCurve), key ^ curves[k].second); }
    for (std::size_t k = 0; k < ng; ++k) { key = core::xxh64(gradients[k].first, sizeof(ParticleGradient), key ^ (gradients[k].second + 64)); }
    if (key != sim.curve_key || sim.curves.empty()) {
        sim.curves.assign(static_cast<std::size_t>(kGpuCurves) * kCurveSamples * 2, 0.0f);
        sim.gradients.assign(2 * kCurveSamples * 2 * 4, 1.0f);
        for (std::size_t k = 0; k < nc; ++k) sample_curve(*curves[k].first, sim.curves, curves[k].second);
        for (std::size_t k = 0; k < ng; ++k) sample_gradient(*gradients[k].first, sim.gradients, gradients[k].second);
        sim.curve_key = key;
    }
    j.tables.assign(sim.curves.begin(), sim.curves.end());
    j.tables.insert(j.tables.end(), sim.gradients.begin(), sim.gradients.end());
    if (step.births) {
        const auto& b = *step.births;
        const auto [low, high] = std::minmax_element(b.slots.begin(), b.slots.end());
        const std::uint32_t span = *high - *low + 1;
        p.births[0] = static_cast<std::uint32_t>(j.tables.size());
        p.births[1] = *low;
        p.births[2] = span;
        p.births[3] = b.integrate;
        if (b.particles.size() > b.integrate) p.counts[2] = 0;
        // Contiguous starts need no indirection. A hole gets a zero in the slot map.
        bool dense = span == b.slots.size();
        for (std::size_t k = 0; dense && k < b.slots.size(); ++k) dense = b.slots[k] == *low + k;
        if (!dense) {
            p.births[2] |= 0x80000000u;
            j.tables.resize(j.tables.size() + span);
            for (std::size_t k = 0; k < b.slots.size(); ++k) j.tables[p.births[0] + (b.slots[k] - *low)] = static_cast<float>(k + 1);
        }
        j.tables.reserve(j.tables.size() + 16 * b.particles.size());
        for (const Particle& part : b.particles) {
            j.tables.insert(j.tables.end(), {
                part.position.x, part.position.y, part.position.z, part.remaining,
                part.velocity.x, part.velocity.y, part.velocity.z, part.lifetime,
                part.rotation.z, part.angular_velocity.z, part.size, std::bit_cast<float>(part.seed),
                std::bit_cast<float>(pack(linear_color(part.color))), part.animated_velocity.x, part.animated_velocity.y, part.animated_velocity.z});
        }
    }
}

// a generated program's pipeline pair, made at its first frame from its file in the shader cache; a failure is reported once
ParticleSource::GraphKernel* ParticleSource::graph_kernel(const graph::GpuProgram& gp, bool* waits) {
    std::unique_ptr<GraphKernel>& k = graph_kernels_[gp.hash];
    if (k == nullptr) k = std::make_unique<GraphKernel>();
    k->used = renderer_.frame_index();
    if (!k->build.started()) (void)k->build.ready(renderer_.device(), [&dev = renderer_.device(), gp, into = k.get()] { build_graph_kernel(dev, gp, *into); });
    if (!k->build.done()) { if (waits != nullptr) *waits = true; return nullptr; }
    return k->ok ? k.get() : nullptr;
}

void ParticleSource::build_graph_kernel(r::Device& dev, const graph::GpuProgram& gp, GraphKernel& k) {
    std::string path, error;
    if (write_graph_program(gp, path, error)) {
        std::vector<shaders::CompileRequest> reqs;
        for (const char* entry : kGraphEntries) reqs.push_back(graph_request(r::shader_target(dev), path, entry));
        if (shaders::compiler_available()) shaders::precompile_batch(reqs);
        const r::RecordGroup group(renderer::particle_pipeline_group());
        k.ok = build_request(dev, reqs[0], "vfx graph program", "vfx-graph", k.simulate, error) && build_request(dev, reqs[1], "vfx graph program", "vfx-graph", k.simulate_live, error);
    }
    if (!k.ok) core::emit(core::Severity::Error, "vfx", "the VFX graph program " + path + " did not build: " + error);
}

// the expansion of a graph output's quads: the camera, the render origin, the output's alignment, flipbook and sizes on screen
void ParticleSource::graph_expand(ExpandParams& e, Target& target_view, const renderer::ProceduralView& view, const GraphOutputDraw& look, const scene::Mat4& local_to_world, std::uint32_t quads) const {
    GraphExpandView v;
    v.camera = view.camera.world;
    v.origin = renderer_.render_origin();
    v.camera_velocity = camera_velocity_;
    v.orthographic = view.camera.camera.orthographic;
    v.tan_half_fov = std::tan(view.camera.camera.fov * 3.14159265f / 360.0f);
    v.ortho_half = view.camera.camera.ortho_size;
    e = graph_expand_params(look, v, local_to_world, quads);
    if (target_view.motion_update == look.motion_update && target_view.motion_frame != renderer_.frame_index()) {
        if (e.camera_velocity[3] != 0) e.camera_velocity[3] = -1;
        return;
    }
    target_view.motion_update = look.motion_update;
    target_view.motion_frame = renderer_.frame_index();
}

// an output texture's store key; one the scenes did not bind goes to the script services' binder once, and warns once when it stays unbound
std::string ParticleSource::graph_texture_key(std::uint64_t asset) {
    if (asset == 0) return {};
    std::string key = renderer_.asset_texture_key(asset);
    if (key.empty() && texture_tried_.insert(asset).second) {
        std::string error;
        const GraphTextureBinder binder = graph_texture_binder();
        if (binder != nullptr && binder(renderer_, asset, error)) key = renderer_.asset_texture_key(asset);
        if (key.empty()) core::emit(core::Severity::Warning, "vfx", "VFX graph output texture " + assets::AssetId{asset}.str() + " is not bound and reads white" + (error.empty() ? std::string() : ": " + error));
    }
    return key;
}

// an output instance's copy of its named shader graph material, made and written before the frame records materials
void ParticleSource::graph_copy(const GraphOutputDraw& look, std::uint64_t output) {
    const renderer::RuntimeMaterial* source = renderer_.graph_material_asset(look.material);
    const bool graph = source != nullptr && source->is_graph();
    GraphCopy& c = graph_copies_[output];
    c.used = renderer_.frame_index();
    const bool stale = c.material != look.material || (c.id != 0 && (!graph || c.graph != source->graph() || c.version != source->version() || c.values.size() != look.shader_values.size()));
    if (stale || (c.id == 0 && graph)) {
        if (c.id != 0) {
            (void)renderer_.destroy_material(c.id);
            std::erase_if(shader_warned_, [&](const auto& w) { return w.first == c.material; });
        }
        c = GraphCopy{};
        c.material = look.material;
        c.used = renderer_.frame_index();
        if (!graph) {
            if (shader_warned_.insert({look.material, std::string()}).second)
                core::emit(core::Severity::Warning, "vfx", "VFX graph output material " + assets::AssetId{look.material}.str() + " is no shader graph material: its ShaderGraphProperty values do not apply");
            return;
        }
        char name[48];
        std::snprintf(name, sizeof name, "vfx/graph-output/%016llx", static_cast<unsigned long long>(output));
        c.id = renderer_.create_material(name, *source);
        c.graph = source->graph();
        c.version = source->version();
    }
    if (c.id == 0) return;
    renderer::RuntimeMaterial* m = renderer_.runtime_material(c.id);
    if (m == nullptr || m->graph() == nullptr) return;
    c.values.resize(look.shader_values.size());
    c.textures.resize(look.shader_values.size());
    for (std::size_t i = 0; i < look.shader_values.size(); ++i) {
        const GraphShaderValue& v = look.shader_values[i];
        const bool texture = v.type == GraphShaderType::Texture2D;
        // a texture value of none leaves the material's own texture; one not bound yet is tried again each frame
        const std::string key = texture && v.texture != 0 ? graph_texture_key(v.texture) : std::string();
        if (c.values[i] == v && c.textures[i] == key && !(texture && v.texture != 0 && key.empty())) continue;
        c.values[i] = v;
        c.textures[i] = key;
        const shadergraph::Property* p = nullptr;
        for (const shadergraph::Property& q : m->graph()->graph.properties) if (q.reference == v.reference) p = &q;
        using T = shadergraph::PropertyType;
        const bool fits = p != nullptr && (v.type == GraphShaderType::Float ? p->type == T::Float || p->type == T::Boolean
                                           : texture ? p->type == T::Texture2D
                                           : v.type == GraphShaderType::Color ? p->type == T::Color || p->type == T::Vector4
                                           : p->type == T::Vector2 || p->type == T::Vector3 || p->type == T::Vector4 || p->type == T::Color);
        if (!fits) {
            if (shader_warned_.insert({look.material, v.reference}).second)
                core::emit(core::Severity::Warning, "vfx", "VFX graph output material " + assets::AssetId{look.material}.str() + " has no shader graph property " + v.reference + " of the ShaderGraphProperty's type");
            continue;
        }
        switch (v.type) {
            case GraphShaderType::Float: (void)m->set_float(v.reference, v.value[0]); break;
            case GraphShaderType::Color: (void)m->set_color(v.reference, schema::Color{v.value[0], v.value[1], v.value[2], v.value[3]}); break;
            case GraphShaderType::Texture2D: if (!key.empty()) (void)m->set_texture(v.reference, key); break;
            default: (void)m->set_vector(v.reference, schema::Vec4{v.value[0], v.value[1], v.value[2], v.value[3]}); break;
        }
    }
}

// the copies of every output of a world's graph systems this frame, whether in view or not
void ParticleSource::graph_copies(System& s) {
    const std::uint64_t world = s.world().id();
    const auto wants = [&](const GraphOutputDraw& look) { return look.enabled && look.material != 0 && !look.shader_values.empty() && renderer_.bound_material(look.material) != 0xFFFFFFFFu; };
    for (const GraphGpuUpdate& u : s.graph_updates())
        for (std::size_t o = 0; o < u.outputs.size(); ++o)
            if (wants(u.outputs[o])) graph_copy(u.outputs[o], graph_output_key(world, u.entity.id(), u.system, static_cast<std::uint32_t>(o)));
    for (const GraphCpuDraw& d : graph_cpu_draws(s))
        if (wants(d.look)) graph_copy(d.look, graph_output_key(world, d.entity.id(), d.system, d.output));
}

const renderer::GpuLod* ParticleSource::graph_mesh(const GraphOutputDraw& look, std::uint64_t output, std::uint64_t entity, std::uint32_t window, std::uint32_t& source_mesh, float& radius) {
    source_mesh = look.mesh != 0 ? renderer_.bound_mesh(look.mesh) : 0u;
    const renderer::GpuMesh* gm = source_mesh != 0 ? renderer_.meshes().mesh(source_mesh) : nullptr;
    if (gm != nullptr && !gm->lods.empty() && gm->lods[0].vertex_count > 0 && gm->lods[0].index_count > 0) {
        const renderer::GpuLod& lod = gm->lods[0];
        mesh_unbound_.erase(look.mesh);
        if (static_cast<std::uint64_t>(window) * lod.vertex_count > kGraphMeshVertexLimit || static_cast<std::uint64_t>(window) * lod.index_count > kGraphMeshIndexLimit) {
            if (mesh_limit_warned_.insert(output).second)
                core::emit(core::Severity::Warning, "vfx", "VFX graph OutputMesh of entity " + std::to_string(entity) + ": " + std::to_string(window) + " particles of mesh " + assets::AssetId{look.mesh}.str() + " (" +
                                                           std::to_string(lod.vertex_count) + " vertices, " + std::to_string(lod.index_count) + " indices) exceed the limit of " + std::to_string(kGraphMeshVertexLimit) +
                                                           " vertices and " + std::to_string(kGraphMeshIndexLimit) + " indices per output: the output draws nothing");
            source_mesh = 0;
            return nullptr;
        }
        mesh_limit_warned_.erase(output);
        const auto far = [](float a, float b) { return std::max(std::fabs(a), std::fabs(b)); };
        const float x = far(gm->bounds_min.x, gm->bounds_max.x), y = far(gm->bounds_min.y, gm->bounds_max.y), z = far(gm->bounds_min.z, gm->bounds_max.z);
        radius = std::sqrt(x * x + y * y + z * z);
        return &lod;
    }
    if (look.mesh == 0) {
        if (mesh_warned_.insert(output).second) core::emit(core::Severity::Warning, "vfx", "a VFX graph OutputMesh names no mesh: it draws nothing");
    } else if (renderer_.awaits_asset(look.mesh)) {
        mesh_unbound_.erase(look.mesh);
    } else {
        // a mesh that streams in draws when it arrives; one still missing after 8 frames warns once
        const auto [it, fresh] = mesh_unbound_.try_emplace(look.mesh, renderer_.frame_index());
        if (!fresh && it->second != 0 && renderer_.frame_index() - it->second > 8) {
            it->second = 0;
            core::emit(core::Severity::Warning, "vfx", "VFX graph output mesh " + assets::AssetId{look.mesh}.str() + " is not bound: the output draws nothing");
        }
    }
    source_mesh = 0;
    return nullptr;
}

std::uint32_t ParticleSource::graph_material(const GraphOutputDraw& look, std::uint64_t output) {
    if (look.material != 0) {
        if (const std::uint32_t m = renderer_.bound_material(look.material); m != 0xFFFFFFFFu) {
            if (look.shader_values.empty()) return m;
            // the copy begin_frame made; one this frame did not see is made now and draws from the next frame
            const auto it = graph_copies_.find(output);
            if (it == graph_copies_.end() || it->second.material != look.material) { graph_copy(look, output); return 0xFFFFFFFFu; }
            return it->second.id == 0 ? m : renderer_.bound_material(it->second.id);
        }
        if (renderer_.awaits_asset(look.material)) return 0xFFFFFFFFu;
        if (material_warned_.insert(look.material).second)
            core::emit(core::Severity::Warning, "vfx", "VFX graph output material " + assets::AssetId{look.material}.str() + " is not bound: the output draws with its own");
    }
    if (look.soft && look.soft_distance > 0 && look.blend != GraphBlend::Opaque) soft_wanted_ = true;
    const std::string base = graph_texture_key(look.texture);
    const std::string normal = look.lit && !look.six_way ? graph_texture_key(look.normal_map) : std::string();
    const std::string positive = look.six_way ? graph_texture_key(look.positive_lightmap) : std::string();
    const std::string negative = look.six_way ? graph_texture_key(look.negative_lightmap) : std::string();
    const std::uint64_t key = graph_output_material_key(look, base, normal, positive, negative);
    // the record holds the textures' indices: a texture removed and added again (a scene released and loaded) makes the material again
    const renderer::MaterialAsset made = graph_output_material(look, base, normal, positive, negative);
    const auto index_of = [&](const char* slot) { const auto it = made.textures.find(slot); return it == made.textures.end() ? 0u : renderer_.textures().find(it->second); };
    const std::uint32_t base_index = index_of("_BaseMap"), normal_index = index_of("_BumpMap");
    const std::uint32_t pos_index = index_of("_PositiveLightmap"), neg_index = index_of("_NegativeLightmap");
    char name[40];
    std::snprintf(name, sizeof name, "vfx/graph/%016llx", static_cast<unsigned long long>(key));
    if (const auto it = graph_materials_.find(key); it != graph_materials_.end()) {
        if (it->second.base == base_index && it->second.normal == normal_index && it->second.positive == pos_index && it->second.negative == neg_index) return it->second.index;
        (void)renderer_.materials().remove(name);
    } else if (renderer_.materials().find(name) != 0xFFFFFFFFu) {
        (void)renderer_.materials().remove(name);
    }
    std::vector<std::string> issues;
    const std::uint32_t index = renderer::add_material_asset(renderer_.materials(), renderer_.textures(), name, made, &load_sprite, issues);
    for (const std::string& i : issues) core::emit(core::Severity::Warning, "vfx", std::string(name) + ": " + i);
    graph_materials_[key] = GraphMaterial{index, index_of("_BaseMap"), index_of("_BumpMap"), index_of("_PositiveLightmap"), index_of("_NegativeLightmap")};
    return index;
}

void ParticleSource::graph_draw(std::vector<renderer::ProceduralDraw>& out, const Target& t, const GraphOutputDraw& look, std::uint32_t material, std::uint32_t quads, const schema::Vec3& lo, const schema::Vec3& hi, std::uint64_t entity) {
    out.push_back(renderer::ProceduralDraw{t.mesh, material, quads * t.per_indices, lo, hi, 0, 1u, entity, true});
    // the camera's transparent order: the sorting layer by name (an unknown one draws as Default), the order in it, then the bounds' depth
    std::uint32_t layer = 0;
    for (const renderer::SortingLayer& l : renderer_.sprite_settings().sorting_layers) if (l.name == look.sorting_layer) layer = l.id;
    out.back().sorting_layer = layer;
    out.back().order_in_layer = static_cast<std::int16_t>(std::clamp(look.sorting_order, -32768, 32767));
    ++drawn_;
}

// a graph system: simulated once per System update whether in view or not, each output expanded per camera that sees the system
void ParticleSource::collect_graph(System& sys, const GraphGpuUpdate& u, const renderer::ProceduralView& view, const renderer::Frustum& frustum, std::uint64_t camera_key, std::vector<renderer::ProceduralDraw>& out) {
    // a system the GPU form cannot draw is taken and dropped, so its updates do not pile up
    if (u.program == nullptr || !u.program->ok || u.program->capacity == 0 || (u.program->outputs == 0 && u.program->triggers.empty()) || u.system > 255) { sys.consume_graph_update(u.entity, u.system, u.update); return; }
    const graph::GpuProgram& gp = *u.program;
    bool waits = false;
    GraphKernel* k = graph_kernel(gp, &waits);
    if (waits) return;
    if (k == nullptr) { sys.consume_graph_update(u.entity, u.system, u.update); return; }
    // off the frame, a program the worker is still compiling or making pipelines of: the update stays with System and merges into the next one
    for (const Shader* sh : {&k->simulate, &k->simulate_live}) if (sh->pipeline.described() && !sh->pipeline.ready_off_frame()) return;
    // the same for a texture its document still brings
    for (const GraphTextureWord& tw : u.textures) if (renderer_.asset_texture_index(tw.asset) == 0 && asset_expected(tw.asset)) return;
    Sim& sim = graph_sims_[{u.entity.id(), u.system}];
    sim.used = renderer_.frame_index();
    const std::uint32_t cap = gp.capacity;
    if (sim.capacity != cap || sim.program != gp.hash || sim.generation != u.generation || sim.world_id != sys.world().id()) {
        sim.world_id = sys.world().id();
        // another program or slot count is a new ring
        release(sim);
        acquire(sim, gp);
        place_records(sim, static_cast<std::uint64_t>(std::max(gp.record_vectors(), 1u)) * 16);
        sim.capacity = cap;
        sim.program = gp.hash;
        sim.generation = u.generation;
        sim.windowed = false;
        sim.simulated = 0;
    }
    const bool simulate = sim.simulated != u.update;
    if (simulate) {
        Job& j = next_job(Kind::Gpu);
        j.sim = &sim;
        j.count = cap;
        j.draw = false;
        j.simulate = true;
        j.kernel = k;
        j.event_entity = u.entity;
        j.event_system = u.system;
        j.event_vectors = gp.event_vectors;
        j.event_slots = gp.event_slots;
        j.event_level = u.event_level;
        j.header = graph_header(gp, u.first_serial, u.spawn, u.seed, u.dt, u.total, u.local_to_world);
        if (u.shifted) {
            j.header.info[2] |= 1u;
            for (int r = 0; r < 3; ++r)
                for (int c = 0; c < 4; ++c) j.header.shift[r * 4 + c] = u.shift.m[c * 4 + r];
        }
        if (gp.depth) {
            depth_.wanted = true;
            if (depth_.valid) {
                j.depth = true;
                j.header.info[2] |= 2u;
                j.header.info[3] = depth_.row;
                std::memcpy(j.header.depth_vp, depth_.view_projection.m, 64);
                std::memcpy(j.header.depth_view, depth_.view.m, 64);
                j.header.depth_info[0] = static_cast<float>(depth_.width); j.header.depth_info[1] = static_cast<float>(depth_.height); j.header.depth_info[2] = depth_.tan_half; j.header.depth_info[3] = depth_.aspect;
                j.header.depth_info2[0] = depth_.ortho_half; j.header.depth_info2[1] = depth_.orthographic ? 1.0f : 0.0f;
                j.header.depth_info2[2] = depth_.far_plane; j.header.depth_info2[3] = depth_.near_plane;
            }
        }
        sim.color_exposure = 1;
        if (gp.color) {
            color_.wanted = true;
            if (color_.valid) {
                j.color = true;
                sim.color_exposure = color_.exposure;
                j.header.time[2] = 1.0f / color_.exposure; j.header.time[3] = color_.exposure;
                j.header.info[2] |= 4u;
                j.header.color[0] = color_.width; j.header.color[1] = color_.height; j.header.color[2] = color_.row; j.header.color[3] = (color_.half ? 1u : 0u) | (color_.srgb ? 2u : 0u);
            }
        }
        j.samples = gp.samples;
        j.props = u.props;
        j.props.resize((static_cast<std::size_t>(gp.property_slots) + gp.triggers.size()) * 4, 0.0f);
        // texture handles: the assets' indices in the global range, so the dispatch reads them in any bindless window
        for (const GraphTextureWord& tw : u.textures) {
            const std::uint32_t word = tw.word;
            const std::uint64_t asset = tw.asset;
            if (word >= j.props.size()) continue;
            std::uint32_t index = renderer_.asset_texture_index(asset);
            // a texture a script set that no scene named: bound once through the services' binder, reported once when it stays unbound
            if (index == 0 && texture_tried_.insert(asset).second) {
                std::string error;
                const GraphTextureBinder binder = graph_texture_binder();
                if (binder != nullptr && binder(renderer_, asset, error)) index = renderer_.asset_texture_index(asset);
                if (index == 0) core::emit(core::Severity::Warning, "vfx", "VFX graph texture " + assets::AssetId{asset}.str() + " is not bound and reads white" + (error.empty() ? std::string() : ": " + error));
            }
            // a texture of another kind than the sampler's view reads none (0), told once per texture
            if (index != 0) {
                const r::TextureType type = renderer_.asset_texture_type(asset);
                const r::TextureType want = tw.kind == GraphTextureKind::Texture3D ? r::TextureType::Texture3D : tw.kind == GraphTextureKind::Cube ? r::TextureType::TextureCube : r::TextureType::Texture2D;
                if (type != want) {
                    if (texture_kind_told_.insert(asset).second)
                        core::emit(core::Severity::Warning, "vfx", "VFX graph texture " + assets::AssetId{asset}.str() + " is not the " + std::string(want == r::TextureType::Texture3D ? "3D texture" : want == r::TextureType::TextureCube ? "cube map" : "2D texture") +
                                                                       " its sampler reads: it reads " + (want == r::TextureType::Texture2D ? "white" : "zero"));
                    index = 0;
                }
            }
            j.props[word] = std::bit_cast<float>(index);
        }
        j.handles.clear();
        for (const auto word : gp.texture_words) j.handles.push_back(std::bit_cast<std::uint32_t>(j.props[word]));
        j.header.more[0] = renderer_.textures().clamp_sampler();
        if (!u.sample_sets.empty()) place_samples(j, u);
        j.tables = u.tables;
        if (j.tables.empty()) j.tables = gp.tables;
        j.sources = u.sources;
        sim.simulated = u.update;
        sys.consume_graph_update(u.entity, u.system, u.update);
        sim.live_first = u.live_first;
        sim.live = u.live;
        sim.windowed = true;
        sim.words = compacts() || std::any_of(u.outputs.begin(), u.outputs.end(), [](const auto& look) { return look.enabled && look.distance_sort; });
    }
    const std::uint32_t quads = std::min(sim.live, cap);
    const bool visible = frustum.intersects_box(u.bounds_min, u.bounds_max);
    if (u.draw && (!visible || quads == 0))
        for (std::uint32_t o = 0; o < gp.outputs && o < u.outputs.size(); ++o) {
            const std::uint64_t output = graph_output_key(sys.world().id(), u.entity.id(), u.system, o);
            if (u.outputs[o].enabled) name_undrawn(output, [&] { return graph_base_material(u.outputs[o], output); });
        }
    if (!u.draw || !visible || quads == 0 || !sim.windowed) return;
    for (std::uint32_t o = 0; o < gp.outputs; ++o) {
        static const GraphOutputDraw none{};
        const GraphOutputDraw& look = o < u.outputs.size() ? u.outputs[o] : none;
        if (!look.enabled) continue;
        const std::uint64_t output = graph_output_key(sys.world().id(), u.entity.id(), u.system, o);
        std::uint32_t source_mesh = 0;
        float radius = 0;
        // a mesh job writes its window and no more: it is not compacted
        const renderer::GpuLod* mesh = look.mesh_output ? graph_mesh(look, output, u.entity.id(), quads, source_mesh, radius) : nullptr;
        if (look.mesh_output && mesh == nullptr) continue;
        const std::uint32_t material = graph_material(look, output);
        if (material == 0xFFFFFFFFu) continue;
        Job& j = next_job(Kind::Gpu);
        j.sim = &sim;
        j.records_base = gp.output_base(o);
        Target& t = target((u.entity.id() << 16) ^ (static_cast<std::uint64_t>(u.system) << 8) ^ (o << 2) ^ 3u, camera_key);
        j.ribbon = o < gp.ribbons.size() && gp.ribbons[o] != 0;
        size_target(t, mesh != nullptr ? quads : cap, j.ribbon ? 2u : mesh != nullptr ? mesh->vertex_count : 4u, mesh != nullptr ? mesh->index_count : 6u, j.ribbon ? UINT32_MAX : source_mesh);
        j.target = &t;
        j.count = quads;
        j.mesh = mesh;
        ExpandParams& e = j.expand;
        graph_expand(e, t, view, look, u.local_to_world, quads);
        if (mesh != nullptr) graph_mesh_params(e, mesh->vertex_count, mesh->index_count);
        e.ring[0] = (sim.live_first + (sim.live - quads)) % cap;
        e.ring[1] = cap;
        // mesh particles expand every slot of the window, a dead one's mesh collapsed
        e.ring[2] = !j.ribbon && mesh == nullptr && (compacts() || look.distance_sort) && sim.words ? 1u : 0u;
        e.ring[3] = look.distance_sort && mesh == nullptr ? 1u : look.youngest_first ? 2u : 0u;
        if (j.ribbon) { e.counts[1] = cap / gp.strips; e.counts[3] = gp.ribbons[o]; }
        j.draw_entry = out.size();
        graph_draw(out, t, look, material, j.ribbon ? cap - gp.strips : quads, u.bounds_min, u.bounds_max, u.entity.id());
        out.back().color_scale = 1.0f / sim.color_exposure;
    }
}

void ParticleSource::collect(renderer::Renderer& rn, const renderer::ProceduralView& view, std::vector<renderer::ProceduralDraw>& out) {
    JAGE_PROFILE_ZONE("vfx.collect", "vfx");
    const CollectTimer timer;
    (void)rn;
    job_count_ = 0;
    drawn_ = 0;
    if (!ready_) return;
    drop_retired();
    ecs::World& w = view.world;
    System* sys = system_of(w);
    const Mat4 cam = world_camera(view.camera.world, renderer_.render_origin());
    {
        // the view camera's velocity over the frame time, in world space and double: its matrix is relative to the render origin
        const schema::Vec3& o = renderer_.render_origin();
        const Mat4& rel = view.camera.world;
        const double at[3] = {static_cast<double>(rel.m[12]) + static_cast<double>(o.x), static_cast<double>(rel.m[13]) + static_cast<double>(o.y), static_cast<double>(rel.m[14]) + static_cast<double>(o.z)};
        const double now = view.settings.time_seconds;
        const auto [it, inserted] = cameras_.try_emplace(view.camera.entity);
        bool fresh = inserted;
        CameraTrack& c = it->second;
        if (fresh || c.frame != view.frame) {
            // a floating origin's move takes the last position along: one move maps it, more start the track afresh
            const std::uint64_t moves = sys != nullptr ? sys->origin_moves() : 0;
            if (!fresh && moves != c.moves) {
                if (moves == c.moves + 1) {
                    const core::Vec3d m = sys->origin().map(core::Vec3d{c.at[0], c.at[1], c.at[2]});
                    c.at[0] = m.x;
                    c.at[1] = m.y;
                    c.at[2] = m.z;
                } else {
                    fresh = true;
                }
            }
            c.moves = moves;
            const double dt = now - c.time;
            c.velocity = !fresh && dt > 0 ? schema::Vec3{static_cast<float>((at[0] - c.at[0]) / dt), static_cast<float>((at[1] - c.at[1]) / dt), static_cast<float>((at[2] - c.at[2]) / dt)} : schema::Vec3{};
            for (int i = 0; i < 3; ++i) c.at[i] = at[i];
            c.time = now;
            c.frame = view.frame;
        }
        camera_velocity_ = c.velocity;
    }
    const schema::Vec3 cpos{cam.m[12], cam.m[13], cam.m[14]};
    const std::uint64_t camera_key = view.camera.entity;
    if (sys != nullptr && view.primary) { sys->set_view(cpos, view.camera.valid); sys->set_gpu(simulates()); sys->set_wind(scene_gusts(renderer_.frame_override()), renderer_.frame_override().gust_ground); }
    const renderer::Frustum frustum = renderer::Frustum::from(view.cull_projection * world_view(view.view, renderer_.render_origin()));
    depth_.wanted = false;
    color_.wanted = false;
    soft_wanted_ = false;
    if (!view.settings.effects.particles) {
        // the camera leaves them out of its picture alone: what stands before it lives on for the other cameras
        if (view.primary && sys != nullptr && !view.camera.camera.effects.particles) {
            for (ecs::ChunkView& cv : sys->emitter_query().chunks())
                for (std::uint32_t row = 0; row < cv.count; ++row)
                    if (ParticleState* st = w.get<ParticleState>(cv.entities()[row]))
                        st->visible = frustum.intersects_box(st->bounds_min, st->bounds_max) || st->bounds_min.x == st->bounds_max.x;
            for (const GraphCandidate& c : sys->graph_runtime().candidates)
                if (auto* gs = w.get<ParticleGraphState>(c.entity)) gs->visible = frustum.intersects_box(gs->bounds_min, gs->bounds_max);
        }
        return;
    }
    // the world's system keeps the queries; a world without one (a bare renderer test) gets them for this call
    std::unique_ptr<ecs::Query> own_emitters, own_trails;
    if (sys == nullptr) {
        own_emitters = std::make_unique<ecs::Query>(w, ecs::QueryDesc{{ecs::type_id<ParticleEmitter>()}, {}, {}, {}, false});
        own_trails = std::make_unique<ecs::Query>(w, ecs::QueryDesc{{ecs::type_id<TrailRenderer>()}, {}, {}, {}, false});
    }
    ecs::Query& q = sys != nullptr ? sys->emitter_query() : *own_emitters;
    // off the frame, the first emitter of a game whose kernels the worker is still making: the particles come with a later frame
    if (!kernels_ready(q)) return;
    std::int64_t cpu_records = 0, sort_keys = 0;
    ecs::Query& tq = sys != nullptr ? sys->trail_query() : *own_trails;
    for (ecs::ChunkView& cv : q.chunks()) {
        for (std::uint32_t row = 0; row < cv.count; ++row) {
            if (!cv.enabled(row)) continue;
            const ecs::Entity e = cv.entities()[row];
            const Modules m = Modules::of(w, e);
            if (m.main == nullptr) continue;
            ParticleState* st = w.get<ParticleState>(e);
            const ParticleData* data = w.get_read<ParticleData>(e);
            if (st == nullptr || data == nullptr) continue;
            if (sys && st->on_gpu && simulates() && !data->particles.empty()) sys->flush_gpu_births(e);
            const ParticleRenderer rd = m.renderer != nullptr ? *m.renderer : ParticleRenderer{};
            const scene::Mat4 emitter = sys != nullptr ? sys->frame_of(e, 0).emitter : scene::Mat4{};
            // particles a script emitted or set since the last update: bounds from them, so they draw in this frame
            if (!st->visible && !st->on_gpu && !data->particles.empty() && sys != nullptr) {
                const Frame f = sys->frame_of(e, 0);
                (void)particle_bounds(m, *st, *data, simulation_to_world(*m.main, f), size_scale(*m.main, f), st->bounds_min, st->bounds_max);
            }
            const bool visible = frustum.intersects_box(st->bounds_min, st->bounds_max) || (st->bounds_min.x == st->bounds_max.x && data->particles.empty() && !st->on_gpu);
            if (view.primary) st->visible = visible;
            if (!visible || (!st->on_gpu && data->particles.empty())) {
                const std::uint64_t key = core::hash_combine(w.id(), e.id());
                if (rd.render_mode != ParticleRenderMode::None) name_undrawn(core::hash_combine(key, rd.material.id), [&] { return material_of(rd.material, rd); });
                const auto& strip = rd.trail_material.id != 0 ? rd.trail_material : rd.material;
                if (Modules::on(m.trails)) name_undrawn(core::hash_combine(key + 1, strip.id), [&] { return material_of(strip, rd); });
            }
            // trails and ribbons (CPU strips)
            if (Modules::on(m.trails) && visible && (data->particles.size() > 1 || m.trails->mode == ParticleTrailMode::PerParticle)) {
                Frame f = sys != nullptr ? sys->frame_of(e, 0) : Frame{};
                const scene::Mat4 to_world = simulation_to_world(*m.main, f);
                const float sscale = size_scale(*m.main, f);
                verts_.clear();
                idx_.clear();
                schema::Vec3 lo{1e30f, 1e30f, 1e30f}, hi{-1e30f, -1e30f, -1e30f};
                const ParticleTrails& tr = *m.trails;
                if (tr.mode == ParticleTrailMode::Ribbon) {
                    const std::uint32_t ribbons = std::max(1u, tr.ribbon_count);
                    for (std::uint32_t rb = 0; rb < ribbons; ++rb) {
                        pts_.clear(); ws_.clear(); cs_.clear();
                        for (std::size_t i = rb; i < data->particles.size(); i += ribbons) {
                            const ParticleLook l = look(m, *st, data->particles[i], to_world, sscale);
                            pts_.push_back(l.position); ws_.push_back(l.size.x); cs_.push_back(l.color);
                        }
                        emit_trail(tr, 0, cpos, lo, hi);
                    }
                } else if (const ParticleTrailData* td = w.get_read<ParticleTrailData>(e)) {
                    std::size_t i = 0, p = 0;
                    const auto& pts_all = td->points;
                    while (i < pts_all.size()) {
                        const std::uint32_t id = pts_all[i].particle;
                        pts_.clear(); ws_.clear(); cs_.clear();
                        while (p < data->particles.size() && data->particles[p].id < id) ++p;
                        const bool live = p < data->particles.size() && data->particles[p].id == id;
                        ParticleLook head;
                        if (live) head = look(m, *st, data->particles[p], to_world, sscale);
                        for (; i < pts_all.size() && pts_all[i].particle == id; ++i) {
                            const TrailPoint& tp = pts_all[i];
                            pts_.push_back(tr.world_space || m.main->simulation_space == ParticleSpace::World ? tp.position : to_world.transform_point(tp.position));
                            ws_.push_back(live ? head.size.x : tp.width * sscale);
                            cs_.push_back(live ? head.color : tp.color);
                        }
                        if (live) { pts_.push_back(head.position); ws_.push_back(head.size.x); cs_.push_back(head.color); }
                        const float pt = live && data->particles[p].lifetime > 0 ? 1 - data->particles[p].remaining / data->particles[p].lifetime : 1;
                        emit_trail(tr, pt, cpos, lo, hi);
                    }
                }
                const ParticleRenderer* r2 = m.renderer;
                const std::uint32_t mat = material_of(r2 != nullptr && r2->trail_material.id != 0 ? r2->trail_material : rd.material, rd);
                if (mat != 0xFFFFFFFFu) strip_job(out, (e.id() << 2) | 1u, camera_key, mat, rd.layers, lo, hi, e.id(), rd.sorting_layer, rd.order_in_layer);
            }
            // an emitter an update put on the GPU path before this source said it has none: the next update simulates it on the CPU
            if (st->on_gpu && !simulates()) continue;
            if (st->on_gpu) {
                // the GPU path: simulate once per System update whether in view or not, expand per camera that sees it
                Sim& sim = sims_[e.id()];
                sim.used = renderer_.frame_index();
                const GpuUpdate* upd = nullptr;
                if (sys != nullptr) for (const GpuUpdate& g : sys->gpu_updates()) if (g.entity == e) upd = &g;
                const bool simulate = upd != nullptr && (sim.world_id != w.id() || sim.simulated != upd->update);
                if (!simulate && (!sim.capacity || sim.world_id != w.id() || !st->gpu_consumed)) continue;
                const std::uint32_t cap = simulate ? upd->capacity : sim.capacity;
                const bool reset = simulate && (upd->reset || sim.world_id != w.id());
                if (sim.capacity != cap || reset) {
                    if (reset) {
                        if (sim.state.buffer.valid()) renderer_.device().destroy(sim.state.buffer);
                    } else sim.before_growth = sim.state;
                    sim.state = {};
                    ensure(renderer_.device(), sim.state, static_cast<std::uint64_t>(cap) * 64,
                           r::BufferUsage::Storage | r::BufferUsage::CopySource | r::BufferUsage::CopyDest, "vfx-gpu-state");
                    sim.world_id = w.id();
                    if (sim.records_units > 0) records_.ranges.give(sim.records_at, sim.records_units);
                    sim.records_units = 0;
                    place_records(sim, records_size(cap, compacts()));
                    sim.capacity = cap;
                    sim.windowed = false;
                }
                // the quads of the serials that may be alive, oldest first, from their ring slots
                const bool windowed = simulate || sim.windowed;
                const std::uint32_t quads = windowed ? std::min(simulate ? upd->live : sim.live, cap) : cap;
                // a ring not yet simulated holds no particle: its range may hold another emitter's old records
                bool sprite = false;
                const std::uint32_t material = visible ? material_of(rd.material, rd, &sprite) : 0xFFFFFFFFu;
                const bool draw = material != 0xFFFFFFFFu && rd.render_mode != ParticleRenderMode::None && quads > 0 && windowed;
                if (!simulate && !draw) continue;
                const bool has_steps = simulate && upd->steps && !upd->steps->empty();
                if (simulate) {
                    sim.simulated = upd->update;
                    sim.live_first = upd->live_first;
                    sim.live = upd->live;
                    sim.windowed = true;
                    st->gpu_consumed = static_cast<std::uint32_t>(upd->update);
                    sim.words = compacts();
                    // the live words after the records, grown when compaction turns on: this simulation writes every slot
                    if (sim.words) place_records(sim, records_size(cap, true));
                    if (has_steps) {
                        const std::vector<GpuStep>& steps = *upd->steps;
                        for (std::size_t si = 0; si + 1 < steps.size(); ++si) {
                            Job& sj = next_job(Kind::Gpu);
                            sj.sim = &sim;
                            sj.count = cap;
                            sj.draw = false;
                            sj.simulate = true;
                            sj.barrier_after = true;
                            gpu_params(sj, sim, steps[si], upd->seed, m, w, sys);
                        }
                    }
                }
                Job& j = next_job(Kind::Gpu);
                j.sim = &sim;
                j.count = cap;
                j.draw = draw;
                if (simulate) {
                    j.simulate = true;
                    j.readback = upd->readback;
                    if (has_steps) {
                        gpu_params(j, sim, upd->steps->back(), upd->seed, m, w, sys);
                    } else {
                        gpu_params(j, sim, upd->first_step(), upd->seed, m, w, sys);
                    }
                }
                if (j.draw) {
                    Target& t = target(e.id() << 2, camera_key);
                    size_target(t, cap, 4, 6, 0);
                    j.target = &t;
                    j.count = quads;
                    expand_params(j, view, m, emitter, quads);
                    j.expand.ring[0] = sim.windowed ? (sim.live_first + (sim.live - quads)) % cap : 0;
                    j.expand.ring[1] = cap;
                    const bool compact = compacts() && sim.words;
                    j.expand.ring[2] = compact ? 1u : 0u;
                    if (sprite) j.expand.sheet[2] = 0;  // a built-in sprite is one frame
                    j.draw_entry = out.size();
                    out.push_back(renderer::ProceduralDraw{t.mesh, material, quads * t.per_indices, st->bounds_min, st->bounds_max, rd.sorting_fudge, rd.layers, e.id(), true});
                    out.back().sorting_layer = rd.sorting_layer;
                    out.back().order_in_layer = rd.order_in_layer;
                    ++drawn_;
                }
                continue;
            }
            if (rd.render_mode == ParticleRenderMode::None || !visible || data->particles.empty()) continue;
            bool sprite = false;
            const std::uint32_t material = material_of(rd.material, rd, &sprite);
            if (material == 0xFFFFFFFFu) continue;
            const renderer::GpuLod* mesh = nullptr;
            std::uint32_t source_mesh = 0;
            if (rd.render_mode == ParticleRenderMode::Mesh) {
                source_mesh = renderer_.bound_mesh(rd.mesh.id);
                const renderer::GpuMesh* gm = renderer_.meshes().mesh(source_mesh);
                if (gm == nullptr || gm->lods.empty()) continue;
                mesh = &gm->lods[0];
            }
            // the CPU path: records in draw order
            const Frame f = sys != nullptr ? sys->frame_of(e, 0) : Frame{};
            const scene::Mat4 to_world = simulation_to_world(*m.main, f);
            const float sscale = size_scale(*m.main, f);
            const auto n = static_cast<std::uint32_t>(data->particles.size());
            Job& j = next_job(Kind::Cpu);
            j.mesh = mesh;
            cpu_records_.build(m, *st, *data, to_world, sscale, rd.sort_mode, cpos, {-cam.m[8], -cam.m[9], -cam.m[10]}, j.records);
            cpu_records += static_cast<std::int64_t>(j.records.size());
            sort_keys += static_cast<std::int64_t>(cpu_records_.sort_keys());
            Target& t = target(e.id() << 2, camera_key);
            size_target(t, n, mesh != nullptr ? mesh->vertex_count : 4, mesh != nullptr ? mesh->index_count : 6, source_mesh);
            j.target = &t;
            j.count = n;
            expand_params(j, view, m, emitter, n);
            if (sprite) j.expand.sheet[2] = 0;  // a built-in sprite is one frame
            out.push_back(renderer::ProceduralDraw{t.mesh, material, n * t.per_indices, st->bounds_min, st->bounds_max, rd.sorting_fudge, rd.layers, e.id(), true});
            out.back().sorting_layer = rd.sorting_layer;
            out.back().order_in_layer = rd.order_in_layer;
            ++drawn_;
        }
    }
    core::counter("cpu-records", "vfx", cpu_records);
    core::counter("record-sort-keys", "vfx", sort_keys);
    System* scene_system = sys;
    if (preview != nullptr) {
        sys = preview;
        if (view.primary) sys->set_view(cpos, view.camera.valid);
    }
    // the VFX graph systems on the GPU form
    if (sys != nullptr && simulates()) {
        instances_.clear();
        for (const GraphGpuUpdate& u : sys->graph_updates()) if (u.program) ++instances_[{u.program->hash, u.program->capacity}];
        std::vector<const GraphGpuUpdate*> linked;
        std::set<std::uint64_t> warming;
        for (const GraphGpuUpdate& u : sys->graph_updates()) {
            if (!u.program || !u.program->event_vectors) {
                collect_graph(*sys, u, view, frustum, camera_key, out);
                continue;
            }
            linked.push_back(&u);
            const GraphKernel* kernel = graph_kernel(*u.program);
            if (!kernel) { warming.insert(u.entity.id()); continue; }
            for (const Shader* sh : {&kernel->simulate, &kernel->simulate_live})
                if (sh->pipeline.described() && !sh->pipeline.ready_off_frame()) warming.insert(u.entity.id());
        }
        std::stable_sort(linked.begin(), linked.end(), [](const auto* a, const auto* b) { return a->event_level < b->event_level; });
        for (const auto* u : linked)
            if (!warming.contains(u->entity.id())) collect_graph(*sys, *u, view, frustum, camera_key, out);
    }
    // the VFX graph systems on the CPU form: their records, as a CPU emitter's
    if (sys != nullptr) {
        if (view.primary)
            for (const GraphCandidate& c : sys->graph_runtime().candidates)
                if (auto* gs = sys->world().get<ParticleGraphState>(c.entity)) gs->visible = frustum.intersects_box(gs->bounds_min, gs->bounds_max);
        for (const GraphCpuDraw& d : graph_cpu_draws(*sys)) {
            if (d.records == nullptr || d.records->records.empty()) continue;
            const graph::OutputRecords& rec = *d.records;
            const std::uint64_t output = graph_output_key(sys->world().id(), d.entity.id(), d.system, d.output);
            const auto n = static_cast<std::uint32_t>(rec.records.size());
            std::uint32_t source_mesh = 0;
            float radius = 0;
            const renderer::GpuLod* mesh = d.look.mesh_output && !rec.strips ? graph_mesh(d.look, output, d.entity.id(), n, source_mesh, radius) : nullptr;
            if (d.look.mesh_output && !rec.strips && mesh == nullptr) continue;
            // the records' bounds hold a unit quad or cube about each particle; a mesh that reaches further grows them
            const float grow = mesh != nullptr ? std::max(0.0f, radius - 0.866f) * rec.size : 0.0f;
            const schema::Vec3 lo{rec.lo[0] - grow, rec.lo[1] - grow, rec.lo[2] - grow}, hi{rec.hi[0] + grow, rec.hi[1] + grow, rec.hi[2] + grow};
            if (!frustum.intersects_box(lo, hi)) {
                name_undrawn(output, [&] { return graph_base_material(d.look, output); });
                continue;
            }
            const std::uint32_t material = graph_material(d.look, output);
            if (material == 0xFFFFFFFFu) continue;
            if (rec.strips) {
                verts_.clear();
                idx_.clear();
                auto low = lo, high = hi;
                const auto points = rec.strip_points.size() / rec.strips;
                for (std::size_t strip = 0; strip < rec.strips; ++strip) {
                    pts_.clear(); widths_.clear(); colors_.clear(); us_.clear();
                    for (std::size_t i = 0; i <= points; ++i) {
                        const auto index = i == points ? 0u : rec.strip_points[strip * points + i];
                        if (!index || rec.strip_start[strip * points + i]) {
                            if (!rec.repeat && us_.size() > 1) for (auto& u : us_) u /= static_cast<float>(us_.size() - 1);
                            ribbon(pts_, widths_, colors_, us_, cpos, renderer_.render_origin(), verts_, idx_, low, high);
                            pts_.clear(); widths_.clear(); colors_.clear(); us_.clear();
                            if (!index) continue;
                        }
                        const auto& r = rec.records[index - 1];
                        pts_.push_back({r.a[0], r.a[1], r.a[2]});
                        widths_.push_back(std::abs(r.b[0]));
                        const auto word = std::bit_cast<std::uint32_t>(r.b[3]);
                        const auto channel = [word](int shift) { return static_cast<float>((word >> shift) & 255u) / 255.0f; };
                        colors_.push_back({channel(0), channel(8), channel(16), channel(24)});
                        us_.push_back(static_cast<float>(us_.size()));
                    }
                }
                const auto key = (d.entity.id() << 16) ^ (static_cast<std::uint64_t>(d.system) << 8) ^ (static_cast<std::uint64_t>(d.output) << 2) ^ 0x83u;
                strip_job(out, key, camera_key, material, 1u, low, high, d.entity.id(), 0, 0, &d.look);
                continue;
            }
            Job& j = next_job(Kind::Cpu);
            j.records.assign(rec.records.begin(), rec.records.end());
            Target& t = target((d.entity.id() << 16) ^ (static_cast<std::uint64_t>(d.system) << 8) ^ (static_cast<std::uint64_t>(d.output) << 2) ^ 0x83u, camera_key);
            size_target(t, n, mesh != nullptr ? mesh->vertex_count : 4, mesh != nullptr ? mesh->index_count : 6, source_mesh);
            j.target = &t;
            j.count = n;
            j.mesh = mesh;
            graph_expand(j.expand, t, view, d.look, d.local_to_world, n);
            if (mesh != nullptr) graph_mesh_params(j.expand, mesh->vertex_count, mesh->index_count);
            if (d.look.distance_sort && n > 1) {
                const auto distance = [&](const ExpandRecord& rec_in) {
                    const auto& e = j.expand;
                    const float x = rec_in.a[0] - e.origin[0] - e.camera[0];
                    const float y = rec_in.a[1] - e.origin[1] - e.camera[1];
                    const float z = rec_in.a[2] - e.origin[2] - e.camera[2];
                    const float d2 = x * x + y * y + z * z;
                    return d2 == d2 ? d2 : 0.0f;
                };
                std::stable_sort(j.records.begin(), j.records.end(), [&](const auto& a, const auto& b) { return distance(a) > distance(b); });
            }
            graph_draw(out, t, d.look, material, n, lo, hi, d.entity.id());
        }
    }
    sys = scene_system;
    // trail renderers
    for (ecs::ChunkView& cv : tq.chunks())
        for (std::uint32_t row = 0; row < cv.count; ++row) {
            if (!cv.enabled(row)) continue;
            const TrailRenderer& tr = cv.get_read<TrailRenderer>()[row];
            if (tr.points.size() < 2) continue;
            const std::size_t n = tr.points.size();
            pts_.resize(n);
            widths_.resize(n);
            colors_.resize(n);
            for (std::size_t i = 0; i < n; ++i) {
                const float along = 1.0f - static_cast<float>(i) / static_cast<float>(n - 1);  // 0 at the head, where the width curve starts
                pts_[i] = tr.points[i].position;
                widths_[i] = evaluate(tr.width, along, 0.5f) * tr.width_multiplier;
                colors_[i] = linear_color(evaluate(tr.color, along, 0.5f));
            }
            verts_.clear();
            idx_.clear();
            schema::Vec3 lo{1e30f, 1e30f, 1e30f}, hi{-1e30f, -1e30f, -1e30f};
            trail_us(pts_, tr.texture_mode, widths_.back(), us_);
            ribbon(pts_, widths_, colors_, us_, cpos, renderer_.render_origin(), verts_, idx_, lo, hi);
            const ecs::Entity e = cv.entities()[row];
            if (const std::uint32_t material = material_of(tr.material, ParticleRenderer{}); material != 0xFFFFFFFFu) strip_job(out, (e.id() << 2) | 2u, camera_key, material, tr.layers, lo, hi, e.id());
        }
    // the compacted draws' blocks, laid out for this frame in the camera's arena: each draw takes its live quads' count from its own (the expansion writes it)
    std::uint64_t words = 0;
    for (std::size_t ji = 0; ji < job_count_; ++ji) {
        Job& j = jobs_[ji];
        if (j.kind != Kind::Gpu || !j.draw || j.expand.ring[2] == 0) continue;
        j.words_at = static_cast<std::uint32_t>(words);
        if (j.expand.ring[3] == 1) words += 4ull * ((j.count + 1u) & ~1u);
        words += (8 + 3 * static_cast<std::uint64_t>((j.sim->capacity + 63) / 64) + 7) / 8 * 8;
    }
    if (words > 0) {
        ViewArena& a = arenas_[camera_key];
        ensure(renderer_.device(), a.blocks, words * 4, r::BufferUsage::Storage | r::BufferUsage::Indirect, "vfx-live-blocks");
        for (std::size_t ji = 0; ji < job_count_; ++ji) {
            const Job& j = jobs_[ji];
            if (j.kind != Kind::Gpu || !j.draw || j.expand.ring[2] == 0) continue;
            out[j.draw_entry].count_args = a.blocks.buffer;
            out[j.draw_entry].count_args_offset = static_cast<std::uint64_t>(j.words_at) * 4;
        }
    }
    if (view.primary) depth_camera_ = view.camera.entity;
    std::erase_if(cameras_, [&](const auto& k) { return view.frame - k.second.frame > 8; });
    // targets no camera drew and GPU simulations no camera collected for a while go back
    for (auto it = targets_.begin(); it != targets_.end();) {
        if (renderer_.frame_index() - it->second.used > 8) { release(it->second); it = targets_.erase(it); } else ++it;
    }
    stale_.clear();
    for (const auto& [id, s] : sims_) if (renderer_.frame_index() - s.used > 8) stale_.push_back(id);
    for (const std::uint64_t id : stale_) { release(sims_[id]); sims_.erase(id); }
    for (auto it = graph_sims_.begin(); it != graph_sims_.end();) {
        if (renderer_.frame_index() - it->second.used > 8) { release(it->second); it = graph_sims_.erase(it); } else ++it;
    }
    // the colour history no program asked for in 8 frames of the primary camera goes
    if (view.primary) color_.unwanted = color_.wanted ? 0u : color_.unwanted + 1u;
    if (color_.unwanted >= 8 && color_.buffer.buffer.valid()) {
        retired_.emplace_back(color_.buffer.buffer, renderer_.frame_index());
        color_.buffer = {};
        color_.valid = false;
    }
    // sample buffers no dispatch read for a while go
    for (auto it = sample_buffers_.begin(); it != sample_buffers_.end();) {
        if (renderer_.frame_index() - it->second.used > 8) { retired_.emplace_back(it->second.buffer, renderer_.frame_index()); it = sample_buffers_.erase(it); } else ++it;
    }
    // copies of outputs no system played for 8 frames
    for (auto it = graph_copies_.begin(); it != graph_copies_.end();) {
        if (renderer_.frame_index() - it->second.used > 8) { if (it->second.id != 0) (void)renderer_.destroy_material(it->second.id); it = graph_copies_.erase(it); } else ++it;
    }
    // programs no system ran for a while (an edit makes a new one) give their pipelines back
    for (auto it = graph_kernels_.begin(); it != graph_kernels_.end();) {
        const bool named = std::any_of(graph_sims_.begin(), graph_sims_.end(), [&](const auto& g) { return g.second.program == it->first; });
        if (!named && it->second->build.done() && renderer_.frame_index() - it->second->used > 600) {
            it->second->simulate.pipeline.release();
            it->second->simulate_live.pipeline.release();
            it = graph_kernels_.erase(it);
        } else {
            ++it;
        }
    }
}

// the replaced buffers, once their frames are done
void ParticleSource::drop_retired() {
    std::erase_if(retired_, [&](const auto& b) {
        if (renderer_.frame_index() - b.second < 2) return false;
        renderer_.device().destroy(b.first);
        return true;
    });
}

// The expansion by vertex capture, recorded before any pass opens: quads, or a mesh's vertices and indices from mesh_copy.
void ParticleSource::record_capture(rg::PassDesc& p, Job& j, Target& t, r::BufferHandle params, r::BufferHandle records, rg::BufferId vertices, rg::BufferId indices) {
    const std::uint32_t count = j.count;
    const Shader* sh = j.mesh != nullptr ? &expand_mesh_ : &expand_;
    const Shader* shi = &expand_indices_;
    r::BufferHandle mesh_vertices, mesh_indices, copy;
    std::uint32_t mesh_vertex_count = 0, mesh_index_count = 0;
    std::uint64_t mesh_vertex_offset = 0, mesh_index_offset = 0, vertex_bytes = 0, index_bytes = 0, index_at = 0;
    bool fresh = false;
    if (j.mesh != nullptr) {
        mesh_vertices = j.mesh->vertices; mesh_indices = j.mesh->indices;
        mesh_vertex_count = j.mesh->vertex_count; mesh_index_count = j.mesh->index_count;
        mesh_vertex_offset = j.mesh->vertex_offset; mesh_index_offset = j.mesh->index_offset;
        vertex_bytes = static_cast<std::uint64_t>(mesh_vertex_count) * sizeof(GpuVertex);
        index_bytes = j.mesh->index_bytes();
        index_at = (vertex_bytes + 15) / 16 * 16;
        ensure(renderer_.device(), t.mesh_copy, index_at + index_bytes, r::BufferUsage::Storage | r::BufferUsage::CopyDest, "vfx-mesh-copy");
        const MeshCopied now{mesh_vertices, mesh_indices, mesh_vertex_offset, mesh_index_offset, mesh_vertex_count, mesh_index_count, j.mesh->index_type};
        fresh = !(t.mesh_copied == now);
        t.mesh_copied = now;
        copy = t.mesh_copy.buffer;
    }
    p.prologue = [sh, shi, params, records, vertices, indices, count, copy, fresh, mesh_vertices, mesh_indices, mesh_vertex_count, mesh_index_count, mesh_vertex_offset, mesh_index_offset, vertex_bytes,
                  index_bytes, index_at](rg::PassContext& ctx) {
        ctx.list.set_parameter_buffer(r::BindingKind::ConstantBuffer, sh->slot("gExpand"), params, 0);
        ctx.list.set_parameter_buffer(r::BindingKind::StorageBuffer, sh->slot("gParticleRecords"), records, 0);
        if (!copy.valid()) {
            (void)ctx.list.capture_vertices(sh->pipeline.get(), {}, ctx.buffer(vertices), 0, 0, count * 4);
            return;
        }
        if (fresh) {
            ctx.list.copy_buffer(mesh_vertices, mesh_vertex_offset, copy, 0, vertex_bytes);
            ctx.list.copy_buffer(mesh_indices, mesh_index_offset, copy, index_at, index_bytes);
        }
        ctx.list.set_parameter_buffer(r::BindingKind::StorageBuffer, sh->slot("gMesh"), copy, 0);
        (void)ctx.list.capture_vertices(sh->pipeline.get(), {}, ctx.buffer(vertices), 0, 0, count * mesh_vertex_count);
        ctx.list.set_parameter_buffer(r::BindingKind::ConstantBuffer, shi->slot("gExpand"), params, 0);
        ctx.list.set_parameter_buffer(r::BindingKind::StorageBuffer, shi->slot("gSourceIndices"), copy, index_at);
        (void)ctx.list.capture_vertices(shi->pipeline.get(), {}, ctx.buffer(indices), 0, 0, count * mesh_index_count);
    };
}

// The capture form: the CPU path only (System::set_gpu(false)), a pass per emitter whose captures run before it opens.
void ParticleSource::record_captures(renderer::Renderer& rn, rg::Graph& g, std::vector<rg::ResourceUse>& reads) {
    for (std::size_t ji = 0; ji < job_count_; ++ji) {
        Job& j = jobs_[ji];
        if (j.kind != Kind::Cpu) continue;
        const r::BufferHandle record_upload = rn.upload_frame_buffer(std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t*>(j.records.data()), j.records.size() * sizeof(Record)), r::BufferUsage::Storage, "vfx-records");
        Target& t = *j.target;
        const rg::BufferId vertices = g.import_buffer(t.vertices.buffer, t.vertices.state, "vfx-vertices");
        rg::BufferId indices;
        if (j.mesh != nullptr) indices = g.import_buffer(t.indices.buffer, t.indices.state, "vfx-mesh-indices");
        ExpandParams expand = j.expand;
        if (j.mesh != nullptr && j.mesh->index_type == r::IndexType::UInt16) expand.counts[2] |= 2u;
        const r::BufferHandle params = rn.upload_frame_buffer(std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t*>(&expand), sizeof expand), r::BufferUsage::Constant, "vfx-expand-params");
        rg::PassDesc p;
        p.name = j.mesh != nullptr ? "vfx-expand-mesh" : "vfx-expand";
        p.writes = {rg::ResourceUse{vertices, rg::Access::ShaderWrite}};
        if (indices.valid()) p.writes.push_back(rg::ResourceUse{indices, rg::Access::ShaderWrite});
        record_capture(p, j, t, params, record_upload, vertices, indices);
        (void)g.add_pass(std::move(p));
        reads.push_back(rg::ResourceUse{vertices, rg::Access::ShaderRead});
        g.export_resource(vertices, r::ResourceState::ShaderRead);
        t.vertices.state = r::ResourceState::ShaderRead;
        if (indices.valid()) {
            reads.push_back(rg::ResourceUse{indices, rg::Access::ShaderRead});
            g.export_resource(indices, r::ResourceState::ShaderRead);
            t.indices.state = r::ResourceState::ShaderRead;
        }
    }
}

// The compute form: the view's simulations in one pass, a dispatch each into its range of the records, then its expansion in one pass (manual 31, "Drawing").
void ParticleSource::record(renderer::Renderer& rn, const renderer::ProceduralView& view, std::vector<rg::ResourceUse>& reads) {
    JAGE_PROFILE_ZONE("vfx.record", "vfx");
    if (!ready_ || view.graph == nullptr) return;
    rg::Graph& g = *view.graph;
    if (capture_) { record_captures(rn, g, reads); return; }
    bool any_gpu = false;
    for (std::size_t ji = 0; ji < job_count_; ++ji) any_gpu = any_gpu || jobs_[ji].kind == Kind::Gpu;
    rg::BufferId records;
    if (any_gpu || records_.old.valid()) records = g.import_buffer(records_.buffer.buffer, records_.buffer.state, "vfx-gpu-records");
    if (records_.old.valid()) {
        // a grown arena: every range where it was
        const rg::BufferId old = g.import_buffer(records_.old, records_.old_state, "vfx-gpu-records-before");
        rg::PassDesc p;
        p.name = "vfx-records-grow";
        p.reads = {rg::ResourceUse{old, rg::Access::CopySource}};
        p.writes = {rg::ResourceUse{records, rg::Access::CopyDest}};
        p.side_effects = true;
        p.execute = [old, records, moves = std::move(records_.moves)](rg::PassContext& ctx) {
            for (const RecordArena::Move& m : moves) ctx.list.copy_buffer(ctx.buffer(old), m.from, ctx.buffer(records), m.to, m.bytes);
        };
        records_.moves = {};
        (void)g.add_pass(std::move(p));
        g.export_resource(old, r::ResourceState::CopySource);
        retired_.emplace_back(records_.old, renderer_.frame_index());
        records_.old = {};
    }
    // the simulations
    struct SimDispatch { const Shader* sh; r::BufferHandle params, tables, depth; rg::BufferId state; std::uint64_t at; std::uint32_t cap; bool graph = false; r::BufferHandle props, sources; rg::BufferId events{}; std::uint32_t instances = 1; bool clear = false; r::BufferHandle samples{}, color{}; bool barrier = false; };
    struct EventSlice { std::size_t page; std::uint32_t base; };
    std::unordered_map<std::uint64_t, EventSlice> slices;
    std::vector<std::uint32_t> event_sizes;
    for (std::size_t ji = 0; ji < job_count_; ++ji) {
        const Job& j = jobs_[ji];
        if (!j.kernel || !j.simulate || !j.event_vectors || slices.contains(j.event_entity.id())) continue;
        if (event_sizes.empty() || event_sizes.back() + j.event_vectors > 1048576u) event_sizes.push_back(0);
        slices.emplace(j.event_entity.id(), EventSlice{event_sizes.size() - 1, event_sizes.back()});
        event_sizes.back() += j.event_vectors;
    }
    struct SimBatch {
        const Job* first;
        rg::BufferId state, events;
        r::BufferHandle depth;
        std::vector<GraphFrameData> frames;
        std::vector<float> props, sources;
        bool clear = false;
        r::BufferHandle samples;  // the batch's gSamples: a kept set buffer, or the first job's sets uploaded with the frame
        bool color = false;       // binds the colour history
    };
    std::vector<SimBatch> batches;
    using BatchKey = std::tuple<std::uint32_t, std::uint32_t, std::uint32_t, bool, bool, std::uint32_t, std::uint64_t, std::uint64_t, std::uint64_t, bool>;
    std::map<BatchKey, std::size_t> current;
    const auto fingerprint = [](const auto& words) {
        return words.empty() ? 0 : core::fnv1a64({reinterpret_cast<const char*>(words.data()), words.size() * sizeof(words.front())});
    };
    std::unordered_map<Tracked*, rg::BufferId> imported;
    std::vector<rg::BufferId> event_buffers;
    std::vector<EventTarget> targets;
    struct ParticleCopy { r::BufferHandle state, readback; std::uint64_t bytes; };
    std::vector<ParticleCopy> particle_copies;
    std::vector<SimDispatch> sims;
    std::vector<rg::ResourceUse> sim_writes;
    std::vector<rg::BufferId> states;
    for (auto size : event_sizes) {
        event_buffers.push_back(g.create_buffer({16ull * size, r::BufferUsage::Storage, r::MemoryKind::Device, "vfx-graph-events"}));
        sim_writes.push_back({event_buffers.back(), rg::Access::ShaderWrite});
    }
    rg::BufferId depth, color_hist;
    r::BufferHandle no_depth;
    for (std::size_t ji = 0; ji < job_count_; ++ji) {
        Job& j = jobs_[ji];
        if (j.kind != Kind::Gpu || !j.simulate) continue;
        Sim& sim = *j.sim;
        Tracked& storage = sim.page ? sim.page->state : sim.state;
        auto& state = imported[&storage];
        if (!state.valid()) {
            state = g.import_buffer(storage.buffer, storage.state, "vfx-gpu-state");
            if (sim.before_growth.buffer.valid()) {
                const auto old = g.import_buffer(sim.before_growth.buffer, sim.before_growth.state, "vfx-state-before");
                rg::PassDesc grow;
                grow.name = "vfx-state-grow";
                grow.side_effects = true;
                grow.reads = {{old, rg::Access::CopySource}};
                grow.writes = {{state, rg::Access::CopyDest}};
                grow.execute = [old, state, bytes = sim.before_growth.size](rg::PassContext& ctx) {
                    ctx.list.copy_buffer(ctx.buffer(old), 0, ctx.buffer(state), 0, bytes);
                };
                (void)g.add_pass(std::move(grow));
                g.export_resource(old, r::ResourceState::CopySource);
                retired_.emplace_back(sim.before_growth.buffer, renderer_.frame_index());
                sim.before_growth = {};
            }
            sim_writes.push_back({state, rg::Access::ShaderWrite});
            states.push_back(state);
            storage.state = r::ResourceState::ShaderWrite;
        }
        if (j.depth && depth_.buffer.buffer.valid() && !depth.valid()) depth = g.import_buffer(depth_.buffer.buffer, depth_.buffer.state, "vfx-depth-history");
        r::BufferHandle depth_buf = j.depth && depth.valid() ? depth_.buffer.buffer : r::BufferHandle{};
        if (!depth_buf.valid()) {
            const float zero[4] = {0, 0, 0, 0};
            if (!no_depth.valid()) no_depth = rn.upload_frame_buffer(std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t*>(zero), sizeof zero), r::BufferUsage::Storage, "vfx-no-depth");
            depth_buf = no_depth;
        }
        if (j.kernel != nullptr) {
            rg::BufferId events;
            if (j.event_vectors) {
                const auto slice = slices.at(j.event_entity.id());
                events = event_buffers[slice.page];
                j.header.offsets[1] = slice.base;
            }
            // the gSamples binding: a kept buffer batches with its own users, sets uploaded with the frame stay with their job
            const std::uint64_t samples_key = !j.samples ? 0u : j.sample_buffer.valid() ? (static_cast<std::uint64_t>(j.sample_buffer.generation) << 32 | j.sample_buffer.index) : (1ull << 63) | ji;
            auto& at = current[{j.event_level, state.index, events.index, sim.words, j.depth, j.header.more[0],
                                fingerprint(j.tables), fingerprint(j.handles), samples_key, j.color}];
            const auto compatible = [&](const SimBatch& batch) {
                const auto& tables = batch.first->tables;
                return batch.first->handles == j.handles && batch.props.size() + j.props.size() <= 4194304u && batch.sources.size() + j.sources.size() <= 4194304u &&
                       tables.size() == j.tables.size() && (tables.empty() || std::memcmp(tables.data(), j.tables.data(), tables.size() * sizeof(float)) == 0);
            };
            if (!at || !compatible(batches[at - 1])) {
                batches.push_back({&j, state, events, depth_buf, {}, {}, {}, false, {}, false});
                if (j.samples) {
                    const float zero[4] = {0, 0, 0, 0};
                    const auto bytes = j.sample_data.empty() ? std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t*>(zero), sizeof zero)
                                                             : std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t*>(j.sample_data.data()), j.sample_data.size() * 4);
                    batches.back().samples = j.sample_buffer.valid() ? j.sample_buffer : rn.upload_frame_buffer(bytes, r::BufferUsage::Storage, "vfx-graph-samples");
                    if (j.color && color_.buffer.buffer.valid() && !color_hist.valid()) color_hist = g.import_buffer(color_.buffer.buffer, color_.buffer.state, "vfx-color-history");
                    batches.back().color = j.color && color_hist.valid();
                }
                at = batches.size();
            }
            auto& batch = batches[at - 1];
            j.header.offsets[0] = sim.slot * sim.page->stride;
            j.header.offsets[2] = static_cast<std::uint32_t>(batch.props.size() / 4);
            j.header.offsets[3] = static_cast<std::uint32_t>(sim.records_at * (kRecordUnit / 16));
            j.header.more[2] = static_cast<std::uint32_t>(batch.sources.size() / 4);
            j.header.more[3] = sim.clear ? sim.page->stride : 0u;
            batch.clear |= sim.clear;
            sim.clear = false;
            batch.frames.push_back(j.header);
            batch.props.insert(batch.props.end(), j.props.begin(), j.props.end());
            batch.sources.insert(batch.sources.end(), j.sources.begin(), j.sources.end());
            if (j.sources.empty()) batch.sources.resize(batch.sources.size() + 4);
            if (j.event_slots) targets.push_back({j.event_entity, j.event_system, sim.generation, sim.slot,
                16ull * (j.header.offsets[0] + sim.capacity * j.header.info[0]), storage.buffer});
            continue;
        }
        if (j.readback && !j.readback->issued) {
            auto& device = rn.device();
            const auto buffer = device.create_buffer({storage.size, r::BufferUsage::CopyDest, r::MemoryKind::Readback, "vfx-particle-readback"});
            if (buffer.valid()) {
                particle_reads_.push_back({buffer, device.frame_index(), j.readback});
                particle_copies.push_back({storage.buffer, buffer, storage.size});
                j.readback->issued = true;
            }
        }
        sims.push_back(SimDispatch{sim.words ? &simulate_live_ : &simulate_,
                                   rn.upload_frame_buffer(std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t*>(&j.params), sizeof j.params), r::BufferUsage::Constant, "vfx-sim-params"),
                                   rn.upload_frame_buffer(std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t*>(j.tables.data()), j.tables.size() * 4), r::BufferUsage::Storage, "vfx-tables"),
                                   depth_buf, state, sim.records_at * kRecordUnit, sim.capacity, false, {}, {}, {}, 1, false, {}, {}, j.barrier_after});
    }
    const auto unbatched = sims.size();
    for (SimBatch& batch : batches) {
        const Job& j = *batch.first;
        const Sim& sim = *j.sim;
        const auto floats = [&](const std::vector<float>& v, std::string_view name) {
            const float zero[4] = {0, 0, 0, 0};
            return v.empty() ? rn.upload_frame_buffer(std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t*>(zero), sizeof zero), r::BufferUsage::Storage, name)
                             : rn.upload_frame_buffer(std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t*>(v.data()), v.size() * 4), r::BufferUsage::Storage, name);
        };
        const auto props = floats(batch.props, "vfx-graph-props"), sources = floats(batch.sources, "vfx-graph-sources"), tables = floats(j.tables, "vfx-graph-tables");
        const auto enqueue = [&](std::uint32_t phase, std::uint32_t lanes) {
            for (auto& h : batch.frames) h.more[1] = phase;
            const auto params = rn.upload_frame_buffer(std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t*>(batch.frames.data()), batch.frames.size() * sizeof(GraphFrameData)),
                                                       r::BufferUsage::Storage, "vfx-graph-frame");
            sims.push_back(SimDispatch{sim.words ? &j.kernel->simulate_live : &j.kernel->simulate, params, tables, batch.depth, batch.state,
                                       0, lanes, true, props, sources, batch.events, static_cast<std::uint32_t>(batch.frames.size()), phase == 4, batch.samples,
                                       batch.samples.valid() ? (batch.color ? color_.buffer.buffer : floats({}, "vfx-no-color")) : r::BufferHandle{}});
        };
        if (batch.clear) enqueue(4, sim.page->stride);
        if (j.event_slots) { enqueue(1, j.event_slots); enqueue(2, 1); }
        enqueue(0, sim.capacity);
        if (j.event_slots) enqueue(3, 1);
    }
    if (sims.size() > unbatched) {
        const auto count = static_cast<std::uint32_t>(sims.size() - unbatched);
        if (auto* sys = system_of(view.world)) sys->report_graph_dispatches(count);
        core::counter("graph-dispatches", "vfx", count);
    }
    if (!sims.empty()) {
        rg::PassDesc p;
        p.name = "vfx-simulate";
        p.writes = std::move(sim_writes);
        p.writes.push_back(rg::ResourceUse{records, rg::Access::ShaderWrite});
        if (depth.valid()) p.reads.push_back(rg::ResourceUse{depth, rg::Access::ShaderRead});
        if (color_hist.valid()) p.reads.push_back(rg::ResourceUse{color_hist, rg::Access::ShaderRead});
        p.side_effects = true;
        p.execute = [sims = std::move(sims), records](rg::PassContext& ctx) {
            const r::BufferHandle out = ctx.buffer(records);
            for (const SimDispatch& d : sims) {
                ctx.list.set_pipeline(d.sh->pipeline.get());
                if (d.graph) {
                    const BatchBind binds[] = {{"gFrames", d.params}, {"gProps", d.props}, {"gSource", d.sources}, {"gEvents", d.events.valid() ? ctx.buffer(d.events) : r::BufferHandle{}}, {"gTables", d.tables}, {"gState", ctx.buffer(d.state)}, {"gParticleRecordsOut", out, d.at}, {"gDepth", d.depth}};
                    bind_batch(ctx.list, *d.sh, binds);
                    if (d.samples.valid()) {
                        const BatchBind more[] = {{"gSamples", d.samples}, {"gColor", d.color}};
                        bind_batch(ctx.list, *d.sh, more);
                    }
                    ctx.list.dispatch((d.cap + 63) / 64, d.instances, 1);
                    if (d.clear && !d.events.valid()) {
                        const r::BufferBarrier clear[] = {{ctx.buffer(d.state), r::ResourceState::ShaderWrite, r::ResourceState::ShaderWrite}};
                        ctx.list.barrier({}, clear);
                    }
                    if (d.events.valid()) {
                        const r::BufferBarrier writes[] = {{ctx.buffer(d.events), r::ResourceState::ShaderWrite, r::ResourceState::ShaderWrite},
                                                           {ctx.buffer(d.state), r::ResourceState::ShaderWrite, r::ResourceState::ShaderWrite}};
                        ctx.list.barrier({}, writes);
                    }
                    continue;
                }
                ctx.list.set_parameter_buffer(r::BindingKind::ConstantBuffer, d.sh->slot("gSim"), d.params, 0);
                ctx.list.set_parameter_buffer(r::BindingKind::StorageBuffer, d.sh->slot("gTables"), d.tables, 0);
                ctx.list.set_parameter_buffer(r::BindingKind::StorageBuffer, d.sh->slot("gState"), ctx.buffer(d.state), 0);
                ctx.list.set_parameter_buffer(r::BindingKind::StorageBuffer, d.sh->slot("gParticleRecordsOut"), out, d.at);
                ctx.list.set_parameter_buffer(r::BindingKind::StorageBuffer, d.sh->slot("gDepth"), d.depth, 0);
                ctx.list.dispatch((d.cap + 63) / 64, 1, 1);
                if (d.barrier) {
                    const r::BufferBarrier step[] = {{ctx.buffer(d.state), r::ResourceState::ShaderWrite, r::ResourceState::ShaderWrite},
                                                     {out, r::ResourceState::ShaderWrite, r::ResourceState::ShaderWrite}};
                    ctx.list.barrier({}, step);
                }
            }
        };
        if (!targets.empty()) {
            auto& device = rn.device();
            auto it = std::find_if(event_reads_.begin(), event_reads_.end(), [](const auto& read) { return read.targets.empty(); });
            auto& read = it == event_reads_.end() ? event_reads_.emplace_back() : *it;
            if (read.bytes < targets.size() * 16u) {
                if (read.buffer.valid()) device.destroy(read.buffer);
                read.bytes = targets.size() * 16u;
                read.buffer = device.create_buffer({read.bytes, r::BufferUsage::CopyDest, r::MemoryKind::Readback, "vfx-event-counts"});
            }
            read.frame = device.frame_index();
            read.world = &view.world;
            read.targets = targets;
            p.epilogue = [targets = std::move(targets), buffer = read.buffer](rg::PassContext& ctx) {
                for (std::size_t i = 0; i < targets.size();) {
                    const auto state = targets[i].state;
                    const r::BufferBarrier before[] = {{state, r::ResourceState::ShaderWrite, r::ResourceState::CopySource}};
                    ctx.list.barrier({}, before);
                    do {
                        ctx.list.copy_buffer(state, targets[i].offset, buffer, i * 16, 16);
                        ++i;
                    } while (i < targets.size() && targets[i].state == state);
                    const r::BufferBarrier after[] = {{state, r::ResourceState::CopySource, r::ResourceState::ShaderWrite}};
                    ctx.list.barrier({}, after);
                }
            };
        }
        if (!particle_copies.empty()) {
            p.epilogue = [events = std::move(p.epilogue), particle_copies = std::move(particle_copies)](rg::PassContext& ctx) {
                if (events) events(ctx);
                for (const auto& copy : particle_copies) {
                    const r::BufferBarrier before[] = {{copy.state, r::ResourceState::ShaderWrite, r::ResourceState::CopySource}};
                    ctx.list.barrier({}, before);
                    ctx.list.copy_buffer(copy.state, 0, copy.readback, 0, copy.bytes);
                    const r::BufferBarrier after[] = {{copy.state, r::ResourceState::CopySource, r::ResourceState::ShaderWrite}};
                    ctx.list.barrier({}, after);
                }
            };
        }
        (void)g.add_pass(std::move(p));
        for (const rg::BufferId state : states) g.export_resource(state, r::ResourceState::ShaderWrite);
        if (depth.valid()) { g.export_resource(depth, r::ResourceState::ShaderRead); depth_.buffer.state = r::ResourceState::ShaderRead; }
        if (color_hist.valid()) { g.export_resource(color_hist, r::ResourceState::ShaderRead); color_.buffer.state = r::ResourceState::ShaderRead; }
    }
    // the expansion: compacted quads first, then the other quads, then mesh particles by their mesh
    std::vector<std::size_t> order;
    for (int pass = 0; pass < 4; ++pass)
        for (std::size_t ji = 0; ji < job_count_; ++ji) {
            const Job& j = jobs_[ji];
            if (j.kind == Kind::Strip || (j.kind == Kind::Gpu && !j.draw)) continue;
            const int group = j.mesh != nullptr ? 3 : j.ribbon ? 2 : j.kind == Kind::Gpu && j.expand.ring[2] != 0 ? 0 : 1;
            if (group == pass) order.push_back(ji);
        }
    const auto sorted_size = [&](std::size_t ji) {
        const auto& j = jobs_[ji];
        return j.kind == Kind::Gpu && !j.mesh && j.expand.ring[2] && j.expand.ring[3] == 1 ? j.count : 0u;
    };
    const auto end_sorted = std::stable_partition(order.begin(), order.end(), [&](std::size_t ji) { return sorted_size(ji) != 0; });
    std::sort(order.begin(), end_sorted, [&](std::size_t a, std::size_t b) { return sorted_size(a) > sorted_size(b); });
    const auto mesh_key = [&](std::size_t ji) { const renderer::GpuLod& m = *jobs_[ji].mesh; return std::tuple(m.vertices.index, m.vertices.generation, m.vertex_offset, m.indices.index, m.indices.generation, m.index_offset, static_cast<std::uint8_t>(m.index_type)); };
    const auto first_mesh = std::find_if(order.begin(), order.end(), [&](std::size_t ji) { return jobs_[ji].mesh != nullptr; });
    std::stable_sort(first_mesh, order.end(), [&](std::size_t a, std::size_t b) { return mesh_key(a) < mesh_key(b); });
    const auto finish = [&] {
        if (records.valid()) { g.export_resource(records, r::ResourceState::ShaderRead); records_.buffer.state = r::ResourceState::ShaderRead; }
    };
    if (order.empty()) { finish(); return; }
    ViewArena& a = arenas_[view.camera.entity];
    Batch batch;
    std::uint32_t strip_jobs = 0, strip_groups = 0;
    std::uint32_t sorted_window = 0;
    std::uint32_t compact_jobs = 0, quad_jobs = 0, quad_groups = 0, compact_groups = 0;
    struct MeshGroup {
        r::BufferHandle vertices, indices;
        std::uint64_t vertex_offset, index_offset;
        Target* target;                      // the first job's, whose mesh_copy the group's dispatches read
        std::uint32_t vertex_count, index_count;
        r::IndexType index_type = r::IndexType::UInt32;
        std::uint32_t jobs = 0, vertex_first = 0, vertex_groups = 0, index_first = 0, index_groups = 0;
        rg::BufferId copy{};
        std::uint64_t index_at = 0;
        bool fresh = false;
    };
    std::vector<MeshGroup> meshes;
    for (const std::size_t ji : order) {
        const Job& j = jobs_[ji];
        const Target& t = *j.target;
        ExpandParams expand = j.expand;
        if (j.mesh != nullptr && j.mesh->index_type == r::IndexType::UInt16) expand.counts[2] |= 2u;
        const std::uint32_t k = batch.add_job(expand);
        BatchJob& b = batch.jobs[k];
        b.places[2] = static_cast<std::uint32_t>(t.vertex_at);
        if (j.kind == Kind::Gpu) b.places[0] = static_cast<std::uint32_t>(j.sim->records_at * kRecordUnit / 16) + j.records_base;
        else batch.add_records(k, j.records);
        if (j.ribbon) {
            b.places[3] = static_cast<std::uint32_t>(t.index_at);
            ++strip_jobs;
            continue;
        }
        if (j.mesh == nullptr) {
            const bool compact = j.kind == Kind::Gpu && j.expand.ring[2] != 0;
            const std::uint32_t groups = (j.count + 63) / 64;
            b.places[3] = compact ? j.words_at : 0;
            if (compact && j.expand.ring[3] == 1) sorted_window = std::max(sorted_window, j.count);
            b.groups[0] = batch.add_groups(k, groups);
            b.groups[1] = compact ? 1u : 0u;
            ++quad_jobs;
            quad_groups += groups;
            if (compact) { ++compact_jobs; compact_groups += groups; }
            continue;
        }
        const renderer::GpuLod& m = *j.mesh;
        if (meshes.empty() || !(meshes.back().vertices == m.vertices) || meshes.back().vertex_offset != m.vertex_offset || !(meshes.back().indices == m.indices) || meshes.back().index_offset != m.index_offset || meshes.back().index_type != m.index_type)
            meshes.push_back(MeshGroup{m.vertices, m.indices, m.vertex_offset, m.index_offset, j.target, m.vertex_count, m.index_count, m.index_type});
        ++meshes.back().jobs;
        b.places[3] = static_cast<std::uint32_t>(t.index_at);
    }
    // the table: the quads (the compacted prefix is the count's), one entry per compacted job for the scan, then per mesh its vertices and its indices
    if (compact_jobs > 0) {
        batch.add_dispatch(0, compact_groups);
        const auto first = static_cast<std::uint32_t>(batch.table.size());
        for (std::uint32_t k = 0; k < compact_jobs; ++k) (void)batch.add_groups(k, 1);
        batch.add_dispatch(first, compact_jobs);
        if (sorted_window) {
            const auto merge = static_cast<std::uint32_t>(batch.table.size());
            for (std::uint32_t k = 0; k < static_cast<std::uint32_t>(end_sorted - order.begin()); ++k)
                batch.jobs[k].groups[2] = batch.add_groups(k, (sorted_size(order[k]) + 255) / 256);
            auto end = end_sorted;
            for (std::uint32_t run = 0; run < sorted_window; run = next_run(run)) {
                while (end != order.begin() && sorted_size(*(end - 1)) <= run) --end;
                const auto last = static_cast<std::size_t>(end - order.begin() - 1);
                const auto n = sorted_size(order[last]);
                if (run < 64) batch.add_dispatch(0, batch.jobs[last].groups[0] + (n + 63) / 64);
                else batch.add_dispatch(merge, batch.jobs[last].groups[2] - merge + (n + 255) / 256);
                batch.dispatches.back().groups[3] = run;
            }
        }
    }
    if (quad_groups > 0) batch.add_dispatch(0, quad_groups);
    const auto strip_at = static_cast<std::uint32_t>(batch.table.size());
    for (std::uint32_t k = quad_jobs; k < quad_jobs + strip_jobs; ++k) {
        const auto groups = (batch.jobs[k].e.counts[0] + 63) / 64;
        batch.jobs[k].groups[0] = batch.add_groups(k, groups);
        strip_groups += groups;
    }
    if (strip_groups) batch.add_dispatch(strip_at, strip_groups);
    std::uint32_t job = quad_jobs + strip_jobs;
    for (MeshGroup& mg : meshes) {
        mg.vertex_first = static_cast<std::uint32_t>(batch.table.size());
        for (std::uint32_t k = job; k < job + mg.jobs; ++k) {
            const ExpandParams& e = batch.jobs[k].e;
            const std::uint32_t groups = (e.counts[0] * e.counts[1] + 63) / 64;
            batch.jobs[k].groups[0] = batch.add_groups(k, groups);
            mg.vertex_groups += groups;
        }
        mg.index_first = static_cast<std::uint32_t>(batch.table.size());
        for (std::uint32_t k = job; k < job + mg.jobs; ++k) {
            const ExpandParams& e = batch.jobs[k].e;
            const std::uint32_t groups = (e.counts[0] * e.counts[3] + 63) / 64;
            batch.jobs[k].groups[2] = batch.add_groups(k, groups);
            mg.index_groups += groups;
        }
        batch.add_dispatch(mg.vertex_first, mg.vertex_groups);
        batch.add_dispatch(mg.index_first, mg.index_groups);
        job += mg.jobs;
    }
    const std::vector<std::uint8_t> bytes = batch.bytes();
    const r::BufferHandle words = rn.upload_frame_buffer(bytes, r::BufferUsage::Storage, "vfx-batch");
    const bool any_gpu_draw = std::any_of(order.begin(), order.end(), [&](std::size_t ji) { return jobs_[ji].kind == Kind::Gpu; });
    const rg::BufferId vertices = g.import_buffer(a.vertices.buffer, a.vertices.state, "vfx-vertices");
    rg::BufferId indices, blocks;
    if (strip_groups || !meshes.empty()) indices = g.import_buffer(a.indices.buffer, a.indices.state, "vfx-mesh-indices");
    if (compact_jobs > 0) blocks = g.import_buffer(a.blocks.buffer, a.blocks.state, "vfx-live-blocks");
    // each mesh in a storage buffer of its own, copied when its group's target holds another one
    rg::PassDesc copies;
    for (MeshGroup& mg : meshes) {
        Target& t = *mg.target;
        const std::uint64_t vertex_bytes = static_cast<std::uint64_t>(mg.vertex_count) * sizeof(GpuVertex);
        mg.index_at = (vertex_bytes + 255) / 256 * 256;
        const r::BufferHandle before = t.mesh_copy.buffer;
        ensure(renderer_.device(), t.mesh_copy, mg.index_at + renderer::index_bytes(mg.index_count, mg.index_type), r::BufferUsage::Storage | r::BufferUsage::CopyDest, "vfx-mesh-copy");
        const MeshCopied now{mg.vertices, mg.indices, mg.vertex_offset, mg.index_offset, mg.vertex_count, mg.index_count, mg.index_type};
        mg.fresh = !(t.mesh_copied == now) || !(t.mesh_copy.buffer == before);
        mg.copy = g.import_buffer(t.mesh_copy.buffer, t.mesh_copy.state, "vfx-mesh-copy");
        if (mg.fresh) copies.writes.push_back(rg::ResourceUse{mg.copy, rg::Access::CopyDest});
        t.mesh_copied = now;
    }
    if (!copies.writes.empty()) {
        copies.name = "vfx-mesh-copy";
        copies.side_effects = true;
        std::vector<MeshGroup> fresh;
        for (const MeshGroup& mg : meshes) if (mg.fresh) fresh.push_back(mg);
        copies.execute = [fresh = std::move(fresh)](rg::PassContext& ctx) {
            for (const MeshGroup& mg : fresh) {
                const r::BufferHandle to = ctx.buffer(mg.copy);
                ctx.list.copy_buffer(mg.vertices, mg.vertex_offset, to, 0, static_cast<std::uint64_t>(mg.vertex_count) * sizeof(GpuVertex));
                ctx.list.copy_buffer(mg.indices, mg.index_offset, to, mg.index_at, renderer::index_bytes(mg.index_count, mg.index_type));
            }
        };
        (void)g.add_pass(std::move(copies));
    }
    rg::PassDesc p;
    p.name = "vfx-expand";
    if (any_gpu_draw) p.reads.push_back(rg::ResourceUse{records, rg::Access::ShaderRead});
    std::vector<std::pair<rg::BufferId, Target*>> mesh_copies;
    for (const MeshGroup& mg : meshes) { p.reads.push_back(rg::ResourceUse{mg.copy, rg::Access::ShaderRead}); mesh_copies.emplace_back(mg.copy, mg.target); }
    p.writes = {rg::ResourceUse{vertices, rg::Access::ShaderWrite}};
    if (indices.valid()) p.writes.push_back(rg::ResourceUse{indices, rg::Access::ShaderWrite});
    if (blocks.valid()) p.writes.push_back(rg::ResourceUse{blocks, rg::Access::ShaderWrite});
    const Shader* expand = compact_jobs > 0 ? &expand_compact_ : &expand_;
    const Shader* strip = &expand_strip_;
    const Shader* distance = &sort_distance_;
    const Shader *count = &count_live_, *scan = &scan_live_, *mesh = &expand_mesh_, *mesh_indices = &expand_indices_;
    const rg::BufferId gpu_records = any_gpu_draw ? records : rg::BufferId{};
    p.execute = [=, meshes = std::move(meshes), dispatches = std::move(batch.dispatches)](rg::PassContext& ctx) {
        // gParticleRecords without a GPU draw reads nothing: gBatch stands in; so does gVertices for a gWords nothing writes (Metal keeps both)
        const r::BufferHandle rec = gpu_records.valid() ? ctx.buffer(gpu_records) : words, out = ctx.buffer(vertices);
        const r::BufferHandle live = blocks.valid() ? ctx.buffer(blocks) : out;
        std::size_t d = 0;
        const auto binds = [&](r::BufferHandle written, r::BufferHandle source, std::uint64_t source_at, r::BufferHandle source_indices, std::uint64_t source_indices_at) {
            return std::array<BatchBind, 6>{BatchBind{"gBatch", words}, BatchBind{"gParticleRecords", rec}, BatchBind{"gVertices", out}, BatchBind{"gWords", written}, BatchBind{"gMesh", source, source_at},
                                            BatchBind{"gSourceIndices", source_indices, source_indices_at}};
        };
        const auto run = [&](const Shader& sh, r::BufferHandle written, std::uint32_t groups, r::BufferHandle source = {}, std::uint64_t source_at = 0, r::BufferHandle source_indices = {}, std::uint64_t source_indices_at = 0) {
            ctx.list.set_pipeline(sh.pipeline.get());
            const auto b = binds(written, source.valid() ? source : words, source_at, source_indices.valid() ? source_indices : words, source_indices_at);
            bind_batch(ctx.list, sh, b);
            ctx.list.push_constants(std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t*>(&dispatches[d]), sizeof(BatchDispatch)));
            dispatch_groups(ctx.list, groups);
            ++d;
        };
        if (compact_jobs > 0) {
            const r::BufferBarrier after_write{live, r::ResourceState::ShaderWrite, r::ResourceState::ShaderWrite};
            run(*count, live, compact_groups);
            ctx.list.barrier({}, std::span<const r::BufferBarrier>(&after_write, 1));
            run(*scan, live, compact_jobs);
            ctx.list.barrier({}, std::span<const r::BufferBarrier>(&after_write, 1));
            if (sorted_window) {
                for (std::uint32_t width = 0; width < sorted_window; width = next_run(width)) {
                    run(*distance, live, dispatches[d].groups[1]);
                    ctx.list.barrier({}, std::span<const r::BufferBarrier>(&after_write, 1));
                }
            }
        }
        if (quad_groups > 0) run(*expand, live, quad_groups);
        const r::BufferHandle mesh_out = indices.valid() ? ctx.buffer(indices) : out;
        if (strip_groups) run(*strip, mesh_out, strip_groups);
        for (const MeshGroup& mg : meshes) {
            const r::BufferHandle source = ctx.buffer(mg.copy);
            run(*mesh, mesh_out, mg.vertex_groups, source, 0, source, mg.index_at);
            run(*mesh_indices, mesh_out, mg.index_groups, source, 0, source, mg.index_at);
        }
    };
    (void)g.add_pass(std::move(p));
    for (const auto& [copy, t] : mesh_copies) { g.export_resource(copy, r::ResourceState::ShaderRead); t->mesh_copy.state = r::ResourceState::ShaderRead; }
    reads.push_back(rg::ResourceUse{vertices, rg::Access::ShaderRead});
    g.export_resource(vertices, r::ResourceState::ShaderRead);
    a.vertices.state = r::ResourceState::ShaderRead;
    if (blocks.valid()) {
        reads.push_back(rg::ResourceUse{blocks, rg::Access::IndirectArgument});
        g.export_resource(blocks, r::ResourceState::IndirectArgument);
        a.blocks.state = r::ResourceState::IndirectArgument;
    }
    if (indices.valid()) {
        reads.push_back(rg::ResourceUse{indices, rg::Access::ShaderRead});
        g.export_resource(indices, r::ResourceState::ShaderRead);
        a.indices.state = r::ResourceState::ShaderRead;
    }
    finish();
}

std::mutex g_sources_mutex;
std::unordered_map<const renderer::Renderer*, std::shared_ptr<ParticleSource>> g_sources;

}  // namespace

void CpuRecords::build(const Modules& m, const ParticleState& state, const ParticleData& data, const scene::Mat4& to_world, float scale,
                       ParticleSort mode, const schema::Vec3& eye, const schema::Vec3& forward, std::vector<ExpandRecord>& records) {
    const auto n = static_cast<std::uint32_t>(data.particles.size());
    const LinearBytes& bytes = linear_bytes();
    const auto append = [&](const ParticleLook& l) {
        ExpandRecord rc;
        put(rc.a, l.position, l.rotation.z);
        put(rc.b, l.size, bits(pack_linear(bytes, l.color)));
        put(rc.c, l.velocity, l.frame);
        rc.d[0] = l.rotation.x; rc.d[1] = l.rotation.y; rc.d[2] = bits(4u | (l.flip_u ? 1u : 0u) | (l.flip_v ? 2u : 0u)); rc.d[3] = 0;
        records.push_back(rc);
    };
    records.clear();
    keys_.clear();
    looks_.clear();
    if (records.capacity() < n) records.reserve(std::max<std::size_t>(n, records.capacity() * 2));
    if (mode != ParticleSort::ByDistance && mode != ParticleSort::ByDepth) {
        for (std::uint32_t i = 0; i < n; ++i) {
            const auto index = mode == ParticleSort::OldestInFront ? n - 1 - i : i;
            append(look(m, state, data.particles[index], to_world, scale));
        }
        return;
    }
    if (keys_.capacity() < n) keys_.reserve(std::max<std::size_t>(n, keys_.capacity() * 2));
    if (looks_.capacity() < n) looks_.reserve(std::max<std::size_t>(n, looks_.capacity() * 2));
    for (std::uint32_t i = 0; i < n; ++i) {
        const auto& l = looks_.emplace_back(look(m, state, data.particles[i], to_world, scale));
        const schema::Vec3 d = l.position - eye;
        const float key = mode == ParticleSort::ByDepth ? dot(d, forward) : dot(d, d);
        keys_.push_back({std::isnan(key) ? -std::numeric_limits<float>::infinity() : key, i});
    }
    // The input index keeps equal distances in emission order without a temporary merge buffer.
    std::sort(keys_.begin(), keys_.end(), [](const Key& a, const Key& b) {
        return a.value == b.value ? a.index < b.index : a.value > b.value;
    });
    for (const Key& key : keys_) append(looks_[key.index]);
}

bool run_expand_probe(r::Device& dev, const ExpandProbe& probe, std::vector<GpuVertex>& vertices, std::vector<std::uint32_t>& indices, bool& captured, std::string& error) {
    vertices.clear();
    indices.clear();
    const bool meshed = !probe.mesh.empty();
    const std::uint32_t count = probe.params.counts[0];
    if (count == 0 || probe.records.size() < count || (meshed && (probe.params.counts[1] != probe.mesh.size() || probe.params.counts[3] != probe.mesh_indices.size()))) { error = "the probe's counts do not match its records and mesh"; return false; }
    captured = expands_by_capture(dev);
    if (captured && !dev.capabilities().vertex_capture) { error = "the device neither writes buffers by compute nor captures vertices"; return false; }
    Shader sh, shi;
    if (!build(dev, captured ? (meshed ? "vsExpandMesh" : "vsExpand") : (meshed ? "csExpandMesh" : "csExpand"), sh, error)) return false;
    if (meshed && !build(dev, captured ? "vsExpandIndices" : "csExpandIndices", shi, error)) return false;
    const auto upload = [&dev](const void* data, std::uint64_t size, std::uint32_t usage, std::string_view name) {
        r::BufferDesc d;
        d.size = std::max<std::uint64_t>(size, 16);
        d.usage = usage;
        d.memory = r::MemoryKind::Upload;
        d.name = name;
        std::vector<std::uint8_t> bytes(static_cast<std::size_t>(d.size), 0);
        if (size > 0) std::memcpy(bytes.data(), data, static_cast<std::size_t>(size));
        return dev.create_buffer(d, bytes);
    };
    const std::uint32_t nv = meshed ? count * probe.params.counts[1] : count * 4, ni = meshed ? count * probe.params.counts[3] : 0;
    const r::BufferHandle params = upload(&probe.params, sizeof probe.params, r::BufferUsage::Constant, "vfx-probe-params");
    const r::BufferHandle records = upload(probe.records.data(), probe.records.size() * sizeof(ExpandRecord), r::BufferUsage::Storage, "vfx-probe-records");
    const r::BufferHandle mesh = upload(probe.mesh.data(), probe.mesh.size() * sizeof(GpuVertex), r::BufferUsage::Storage, "vfx-probe-mesh");
    const r::BufferHandle mesh_indices = upload(probe.mesh_indices.data(), probe.mesh_indices.size() * 4, r::BufferUsage::Storage, "vfx-probe-mesh-indices");
    r::BufferDesc od;
    od.usage = r::BufferUsage::Vertex | r::BufferUsage::Index | r::BufferUsage::Storage | r::BufferUsage::CopySource;
    od.size = std::max<std::uint64_t>(static_cast<std::uint64_t>(nv) * sizeof(GpuVertex), 16);
    od.name = "vfx-probe-vertices";
    const r::BufferHandle out_vertices = dev.create_buffer(od);
    od.size = std::max<std::uint64_t>(static_cast<std::uint64_t>(ni) * 4, 16);
    od.name = "vfx-probe-indices";
    const r::BufferHandle out_indices = dev.create_buffer(od);
    r::BufferDesc rd;
    rd.usage = r::BufferUsage::CopyDest;
    rd.memory = r::MemoryKind::Readback;
    rd.size = static_cast<std::uint64_t>(nv) * sizeof(GpuVertex) + static_cast<std::uint64_t>(ni) * 4;
    rd.name = "vfx-probe-readback";
    const r::BufferHandle readback = dev.create_buffer(rd);
    r::BufferHandle batch_words;
    r::CommandList* cl = dev.create_command_list(r::QueueType::Graphics, "vfx-expand-probe");
    cl->begin();
    const auto bind_capture = [&](const Shader& s) {
        cl->set_parameter_buffer(r::BindingKind::ConstantBuffer, s.slot("gExpand"), params, 0);
        cl->set_parameter_buffer(r::BindingKind::StorageBuffer, s.slot("gParticleRecords"), records, 0);
    };
    if (captured) {
        bind_capture(sh);
        if (meshed) cl->set_parameter_buffer(r::BindingKind::StorageBuffer, sh.slot("gMesh"), mesh, 0);
        (void)cl->capture_vertices(sh.pipeline.get(), {}, out_vertices, 0, 0, nv);
        if (meshed) {
            bind_capture(shi);
            cl->set_parameter_buffer(r::BindingKind::StorageBuffer, shi.slot("gSourceIndices"), mesh_indices, 0);
            (void)cl->capture_vertices(shi.pipeline.get(), {}, out_indices, 0, 0, ni);
        }
    } else {
        // the batched form of a view's expansion, with this one job
        Batch batch;
        const std::uint32_t k = batch.add_job(probe.params);
        batch.add_records(k, probe.records);
        if (meshed) {
            batch.jobs[k].groups[0] = batch.add_groups(k, (nv + 63) / 64);
            batch.add_dispatch(batch.jobs[k].groups[0], (nv + 63) / 64);
            batch.jobs[k].groups[2] = batch.add_groups(k, (ni + 63) / 64);
            batch.add_dispatch(batch.jobs[k].groups[2], (ni + 63) / 64);
        } else {
            batch.jobs[k].groups[0] = batch.add_groups(k, (count + 63) / 64);
            batch.add_dispatch(0, (count + 63) / 64);
        }
        const std::vector<std::uint8_t> words = batch.bytes();
        batch_words = upload(words.data(), words.size(), r::BufferUsage::Storage, "vfx-probe-batch");
        r::ComputePassDesc cp;
        cp.name = "vfx-expand-probe";
        cl->begin_compute_pass(cp);
        const auto run = [&](const Shader& s, std::uint32_t d, r::BufferHandle written, std::uint32_t groups) {
            const BatchBind binds[] = {{"gBatch", batch_words}, {"gParticleRecords", batch_words}, {"gVertices", out_vertices}, {"gWords", written}, {"gMesh", mesh}, {"gSourceIndices", mesh_indices}};
            cl->set_pipeline(s.pipeline.get());
            bind_batch(*cl, s, binds);
            cl->push_constants(std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t*>(&batch.dispatches[d]), sizeof(BatchDispatch)));
            dispatch_groups(*cl, groups);
        };
        if (meshed) {
            run(sh, 0, out_indices, (nv + 63) / 64);
            run(shi, 1, out_indices, (ni + 63) / 64);
        } else {
            run(sh, 0, out_vertices, (count + 63) / 64);
        }
        cl->end_compute_pass();
    }
    const r::BufferBarrier to_copy[] = {{out_vertices, r::ResourceState::ShaderWrite, r::ResourceState::CopySource}, {out_indices, r::ResourceState::ShaderWrite, r::ResourceState::CopySource}};
    cl->barrier({}, to_copy);
    cl->copy_buffer(out_vertices, 0, readback, 0, static_cast<std::uint64_t>(nv) * sizeof(GpuVertex));
    if (ni > 0) cl->copy_buffer(out_indices, 0, readback, static_cast<std::uint64_t>(nv) * sizeof(GpuVertex), static_cast<std::uint64_t>(ni) * 4);
    cl->end();
    r::CommandList* lists[] = {cl};
    dev.wait(r::QueueType::Graphics, dev.submit(r::QueueType::Graphics, lists));
    const auto* mapped = static_cast<const std::uint8_t*>(dev.map(readback));
    if (mapped != nullptr) {
        vertices.resize(nv);
        std::memcpy(vertices.data(), mapped, static_cast<std::size_t>(nv) * sizeof(GpuVertex));
        indices.resize(ni);
        if (ni > 0) std::memcpy(indices.data(), mapped + static_cast<std::size_t>(nv) * sizeof(GpuVertex), static_cast<std::size_t>(ni) * 4);
    }
    dev.unmap(readback);
    dev.destroy_command_list(cl);
    for (const r::BufferHandle b : {params, records, mesh, mesh_indices, out_vertices, out_indices, readback, batch_words}) if (b.valid()) dev.destroy(b);
    sh.pipeline.release();
    shi.pipeline.release();
    if (mapped == nullptr) { error = "the expanded vertices did not read back"; return false; }
    if (const std::string gpu = r::gpu_error_text(dev); !gpu.empty()) { error = gpu; return false; }
    return true;
}

ExpandParams graph_expand_params(const GraphOutputDraw& look, const GraphExpandView& view, const scene::Mat4& local_to_world, std::uint32_t quads) {
    const Mat4& cam = view.camera;
    const schema::Quat q = rotation_of(local_to_world);
    ExpandParams e{};
    put(e.right, normalize(schema::Vec3{cam.m[0], cam.m[1], cam.m[2]}), 0);
    put(e.up, normalize(schema::Vec3{cam.m[4], cam.m[5], cam.m[6]}), 0);
    put(e.forward, normalize(schema::Vec3{-cam.m[8], -cam.m[9], -cam.m[10]}), 0);
    put(e.camera, {cam.m[12], cam.m[13], cam.m[14]}, 0);
    put(e.origin, view.origin, 0);
    e.local_rot[0] = q.x; e.local_rot[1] = q.y; e.local_rot[2] = q.z; e.local_rot[3] = q.w;
    e.stretch[0] = 1;
    e.stretch[3] = static_cast<float>(look.alignment);
    e.sizes[0] = look.min_size;
    e.sizes[1] = look.max_size;
    e.sizes[2] = view.orthographic ? view.ortho_half : view.tan_half_fov;
    e.sizes[3] = view.orthographic ? 1.0f : 0.0f;
    // a flipbook wraps its frame index, and its last frame blends into its first
    e.sheet[0] = static_cast<float>(look.flipbook_x); e.sheet[1] = static_cast<float>(look.flipbook_y);
    e.sheet[2] = look.flipbook_x * look.flipbook_y > 1 ? 1.0f : 0.0f;
    e.sheet[3] = 1;
    e.counts[0] = quads; e.counts[1] = 4; e.counts[2] = 1; e.counts[3] = 6;
    const float motion = look.motion_vectors && !look.material ? (look.motion_seconds > 0 ? look.motion_seconds : -1.0f) : 0.0f;
    put(e.camera_velocity, view.camera_velocity, motion);
    if (look.local_motion && look.motion_seconds > 0 && !look.material) {
        const auto previous = look.motion_previous * local_to_world.inverse();
        for (int row = 0; row < 3; ++row) for (int c = 0; c < 4; ++c)
            e.motion_delta[row * 4 + c] = (row == c ? 1.0f : 0.0f) - previous.m[c * 4 + row];
    }
    e.ring[0] = 0; e.ring[1] = quads; e.ring[2] = 0; e.ring[3] = 0;
    return e;
}

void graph_mesh_params(ExpandParams& e, std::uint32_t vertices, std::uint32_t indices) {
    e.counts[1] = vertices;
    e.counts[3] = indices;
    e.pivot_mode[3] = 6;  // kGraphMeshMode in vfx_particles.slang
    // a mesh output writes the motion of a still surface
    e.camera_velocity[3] = 0;
    for (float& m : e.motion_delta) m = 0;
}

bool write_graph_program(const graph::GpuProgram& gp, std::string& path, std::string& error) {
    if (!gp.ok) { error = "the system did not generate"; return false; }
    path = graph_path(gp);
    if (shaders::has_request_index()) return true;
    const std::string dir = platform::join(shaders::cache_directory(), "vfx");
    const platform::EngineRootAccess own_folder(platform::EngineRoot::ShaderCache, dir, platform::EngineFolderOnly{});
    if (!platform::create_directories(dir)) { error = "cannot create " + dir; return false; }
    std::string existing;
    if (platform::read_text(path, existing) && existing == gp.source) return true;
    if (!platform::write_text(path, gp.source)) { error = "cannot write " + path; return false; }
    return true;
}

bool check_graph_program(const graph::GpuProgram& gp, std::string_view target, std::string_view profile, std::string& report, std::string& error) {
    shaders::Target t = shaders::Target::Metal;
    if (!shaders::parse_target(target, t)) { error = "unknown target " + std::string(target); return false; }
    std::string path;
    if (!write_graph_program(gp, path, error)) return false;
    for (const char* entry : kGraphEntries) {
        const shaders::CompileRequest req = graph_request(t, path, entry, profile);
        const shaders::CompileResult r = std::move(shaders::compile_batch({&req, 1}).front());  // with its uniformity check
        if (!r.ok) { error = std::string(entry) + ": " + r.diagnostics; return false; }
        char line[256];
        std::snprintf(line, sizeof line, "%s: %zu bytes, %zu bindings, %zu non-uniform resource indices\n", entry, r.code.size(), r.bindings.size(), r.non_uniform.size());
        report += line;
    }
    return true;
}

bool run_graph_probe(r::Device& dev, const graph::GpuProgram& gp, const std::vector<GraphProbeFrame>& frames, GraphProbeResult& out, std::string& error) {
    if (gp.event_vectors) { error = "a GPU event needs its linked systems in a world"; return false; }
    return run_graph_probes(dev, {&gp, 1}, {&frames, 1}, {&out, 1}, error);
}

bool run_graph_probes(r::Device& dev, std::span<const graph::GpuProgram> programs, std::span<const std::vector<GraphProbeFrame>> frames,
                      std::span<GraphProbeResult> results, std::string& error) {
    if (expands_by_capture(dev)) { error = "the device runs no compute that writes buffers: the GPU form does not run on it"; return false; }
    if (programs.empty() || frames.empty() || frames.size() % programs.size() || frames.size() != results.size() ||
        frames.size() / programs.size() > 2) { error = "invalid probe size"; return false; }
    const auto instances = static_cast<std::uint32_t>(frames.size() / programs.size());
    for (std::size_t i = programs.size(); i < frames.size(); ++i) {
        const auto& first = frames[i % programs.size()];
        if (frames[i].size() != first.size()) { error = "mismatched probe frames"; return false; }
        for (std::size_t n = 0; n < first.size(); ++n)
            if (first[n].tables != frames[i][n].tables || first[n].depth != frames[i][n].depth || frames[i][n].sources.size() % 4) {
                error = "incompatible probe inputs";
                return false;
            }
    }
    struct Probe { Shader sh; Tracked state, records; };
    std::vector<Probe> probes(programs.size());
    std::uint32_t vectors = 0;
    for (std::size_t i = 0; i < programs.size(); ++i) {
        const auto& gp = programs[i];
        if (!gp.ok || !gp.capacity || frames[i].size() != frames.front().size()) { error = "invalid probe program or frames"; return false; }
        vectors = std::max(vectors, gp.event_vectors);
        std::string path;
        if (!write_graph_program(gp, path, error)) return false;
        if (!build_request(dev, graph_request(r::shader_target(dev), path, "csSimulateLive"), "vfx graph program", "vfx-graph-probe", probes[i].sh, error)) return false;
    }
    Tracked events;
    if (vectors) ensure(dev, events, 16ull * instances * vectors, r::BufferUsage::Storage, "vfx-graph-probe-events");
    for (std::size_t i = 0; i < programs.size(); ++i) {
        const auto& gp = programs[i];
        const std::uint64_t state_bytes = static_cast<std::uint64_t>(gp.state_vectors()) * 16, record_bytes = static_cast<std::uint64_t>(std::max(gp.record_vectors(), 1u)) * 16;
        auto& state = probes[i].state; auto& records = probes[i].records;
        ensure(dev, state, state_bytes * instances, r::BufferUsage::Storage | r::BufferUsage::CopySource, "vfx-graph-probe-state");
        ensure(dev, records, record_bytes * instances, r::BufferUsage::Storage | r::BufferUsage::CopySource, "vfx-graph-probe-records");
    }
    const auto upload = [&dev](const void* data, std::uint64_t size, std::uint32_t usage, std::string_view name) {
        r::BufferDesc d;
        d.size = std::max<std::uint64_t>(size, 16);
        d.usage = usage;
        d.memory = r::MemoryKind::Upload;
        d.name = name;
        std::vector<std::uint8_t> bytes(static_cast<std::size_t>(d.size), 0);
        if (size > 0) std::memcpy(bytes.data(), data, static_cast<std::size_t>(size));
        return dev.create_buffer(d, bytes);
    };
    const float zero[4] = {0, 0, 0, 0};
    std::vector<r::BufferHandle> frame_buffers;
    for (std::size_t frame = 0; frame < frames.front().size(); ++frame) for (std::size_t i = 0; i < programs.size(); ++i) {
        const auto& gp = programs[i];
        auto& [sh, state, records] = probes[i];
        std::vector<GraphFrameData> headers;
        std::vector<float> props, sources;
        const auto words = (static_cast<std::size_t>(gp.property_slots) + gp.triggers.size()) * 4;
        for (std::uint32_t instance = 0; instance < instances; ++instance) {
            const auto& f = frames[instance * programs.size() + i][frame];
            GraphFrameData h = graph_header(gp, f.first_serial, f.spawn, f.seed, f.dt, f.total, f.local_to_world);
            if (f.shifted) {
                h.info[2] |= 1u;
                for (int r = 0; r < 3; ++r)
                    for (int c = 0; c < 4; ++c) h.shift[r * 4 + c] = f.shift.m[c * 4 + r];
            }
            const bool depth_rows = !f.depth.empty() && f.depth_width > 0 && f.depth_height > 0;
            if (depth_rows) {
                h.info[2] |= 2u;
                h.info[3] = f.depth_row;
                std::memcpy(h.depth_vp, f.depth_view_projection.m, 64);
                std::memcpy(h.depth_view, f.depth_view.m, 64);
                h.depth_info[0] = static_cast<float>(f.depth_width); h.depth_info[1] = static_cast<float>(f.depth_height); h.depth_info[2] = f.depth_tan_half; h.depth_info[3] = f.depth_aspect;
                h.depth_info2[0] = f.depth_ortho_half; h.depth_info2[1] = f.depth_orthographic ? 1.0f : 0.0f;
                h.depth_info2[2] = f.depth_far; h.depth_info2[3] = f.depth_near;
            }
            h.more[0] = f.sampler;
            if (!f.color.empty() && f.color_width > 0 && f.color_height > 0) {
                h.info[2] |= 4u;
                h.color[0] = f.color_width; h.color[1] = f.color_height; h.color[2] = f.color_row; h.color[3] = f.color_half ? 1u : 0u;
                h.time[2] = 1.0f / f.color_exposure; h.time[3] = f.color_exposure;
            }
            h.offsets[0] = instance * gp.state_vectors();
            h.offsets[1] = instance * vectors;
            h.offsets[2] = static_cast<std::uint32_t>(props.size() / 4);
            h.offsets[3] = instance * gp.record_vectors();
            h.more[2] = static_cast<std::uint32_t>(sources.size() / 4);
            headers.push_back(h);
            const auto next = props.size() + words;
            props.insert(props.end(), f.props.begin(), f.props.end());
            props.resize(next, 0.0f);
            sources.insert(sources.end(), f.sources.begin(), f.sources.end());
        }
        const auto& f = frames[i][frame];
        const bool depth_rows = !f.depth.empty() && f.depth_width > 0 && f.depth_height > 0, color_rows = !f.color.empty() && f.color_width > 0 && f.color_height > 0;
        const r::BufferHandle samples = f.samples.empty() ? upload(zero, sizeof zero, r::BufferUsage::Storage, "vfx-graph-probe-samples") : upload(f.samples.data(), f.samples.size() * 4, r::BufferUsage::Storage, "vfx-graph-probe-samples");
        const r::BufferHandle color = color_rows ? upload(f.color.data(), f.color.size() * 4, r::BufferUsage::Storage, "vfx-graph-probe-color") : upload(zero, sizeof zero, r::BufferUsage::Storage, "vfx-graph-probe-color");
        frame_buffers.insert(frame_buffers.end(), {samples, color});
        const r::BufferHandle depth = depth_rows ? upload(f.depth.data(), f.depth.size() * 4, r::BufferUsage::Storage, "vfx-graph-probe-depth") : upload(zero, sizeof zero, r::BufferUsage::Storage, "vfx-graph-probe-depth");
        frame_buffers.push_back(depth);
        const auto& tables = f.tables.empty() ? gp.tables : f.tables;
        const r::BufferHandle pb = upload(props.data(), props.size() * 4, r::BufferUsage::Storage, "vfx-graph-probe-props");
        const r::BufferHandle tb = upload(tables.data(), tables.size() * 4, r::BufferUsage::Storage, "vfx-graph-probe-tables");
        const r::BufferHandle sb = upload(sources.data(), sources.size() * 4, r::BufferUsage::Storage, "vfx-graph-probe-sources");
        frame_buffers.insert(frame_buffers.end(), {pb, tb, sb});
        r::CommandList* cl = dev.create_command_list(r::QueueType::Graphics, "vfx-graph-probe");
        cl->begin();
        r::ComputePassDesc cp;
        cp.name = "vfx-graph-probe";
        cl->begin_compute_pass(cp);
        const auto dispatch = [&](std::uint32_t phase, std::uint32_t lanes) {
            for (auto& h : headers) h.more[1] = phase;
            const r::BufferHandle params = upload(headers.data(), headers.size() * sizeof(GraphFrameData), r::BufferUsage::Storage, "vfx-graph-probe-frame");
            frame_buffers.push_back(params);
            cl->set_pipeline(sh.pipeline.get());
            const BatchBind binds[] = {{"gFrames", params}, {"gProps", pb}, {"gSource", sb}, {"gEvents", events.buffer}, {"gTables", tb}, {"gState", state.buffer}, {"gParticleRecordsOut", records.buffer}, {"gDepth", depth}, {"gSamples", samples}, {"gColor", color}};
            bind_batch(*cl, sh, binds);
            cl->dispatch((lanes + 63) / 64, instances, 1);
            if (gp.event_vectors) {
                const r::BufferBarrier writes[] = {{events.buffer, r::ResourceState::ShaderWrite, r::ResourceState::ShaderWrite},
                                                   {state.buffer, r::ResourceState::ShaderWrite, r::ResourceState::ShaderWrite}};
                cl->barrier({}, writes);
            }
        };
        if (gp.event_slots) { dispatch(1, gp.event_slots); dispatch(2, 1); }
        dispatch(0, gp.capacity);
        if (gp.event_slots) dispatch(3, 1);
        cl->end_compute_pass();
        cl->end();
        r::CommandList* lists[] = {cl};
        dev.wait(r::QueueType::Graphics, dev.submit(r::QueueType::Graphics, lists));
        dev.destroy_command_list(cl);
    }
    bool success = true;
    for (std::size_t i = 0; i < programs.size(); ++i) {
        const auto& gp = programs[i];
        auto& [sh, state, records] = probes[i];
        const std::uint64_t state_bytes = static_cast<std::uint64_t>(gp.state_vectors()) * 16, record_bytes = static_cast<std::uint64_t>(std::max(gp.record_vectors(), 1u)) * 16;
        r::BufferDesc rd;
        rd.usage = r::BufferUsage::CopyDest;
        rd.memory = r::MemoryKind::Readback;
        rd.size = (state_bytes + record_bytes) * instances;
        rd.name = "vfx-graph-probe-readback";
        const r::BufferHandle readback = dev.create_buffer(rd);
        r::CommandList* cl = dev.create_command_list(r::QueueType::Graphics, "vfx-graph-probe-read");
        cl->begin();
        const r::BufferBarrier to_copy[] = {{state.buffer, r::ResourceState::ShaderWrite, r::ResourceState::CopySource}, {records.buffer, r::ResourceState::ShaderWrite, r::ResourceState::CopySource}};
        cl->barrier({}, to_copy);
        cl->copy_buffer(state.buffer, 0, readback, 0, state_bytes * instances);
        cl->copy_buffer(records.buffer, 0, readback, state_bytes * instances, record_bytes * instances);
        cl->end();
        r::CommandList* lists[] = {cl};
        dev.wait(r::QueueType::Graphics, dev.submit(r::QueueType::Graphics, lists));
        const auto* mapped = static_cast<const std::uint8_t*>(dev.map(readback));
        if (mapped != nullptr) for (std::uint32_t n = 0; n < instances; ++n) {
            auto& out = results[n * programs.size() + i];
            out.state.resize(static_cast<std::size_t>(state_bytes / 4));
            out.records.resize(static_cast<std::size_t>(gp.record_vectors()) * 4);
            std::memcpy(out.state.data(), mapped + n * state_bytes, static_cast<std::size_t>(state_bytes));
            std::memcpy(out.records.data(), mapped + state_bytes * instances + n * record_bytes, out.records.size() * 4);
        }
        if (mapped) dev.unmap(readback);
        dev.destroy_command_list(cl);
        for (const r::BufferHandle b : {readback, state.buffer, records.buffer}) if (b.valid()) dev.destroy(b);
        sh.pipeline.release();
        if (!mapped) success = false;
    }
    if (events.buffer.valid()) dev.destroy(events.buffer);
    for (const r::BufferHandle b : frame_buffers) dev.destroy(b);
    if (!success) { error = "the state did not read back"; return false; }
    if (const std::string gpu = r::gpu_error_text(dev); !gpu.empty()) { error = gpu; return false; }
    return true;
}

std::uint32_t record_color(const schema::Color& c) noexcept { return pack_linear(linear_bytes(), c); }
std::int64_t collect_ns() noexcept { return g_collect_ns.load(std::memory_order_relaxed); }
std::int64_t collect_cpu_ns() noexcept { return g_collect_cpu_ns.load(std::memory_order_relaxed); }
std::int64_t decal_queue_cpu_ns() noexcept { return g_decal_queue_cpu_ns.load(std::memory_order_relaxed); }

void set_graph_preview(renderer::Renderer& r, System* preview) {
    const std::lock_guard<std::mutex> lock(g_sources_mutex);
    const auto it = g_sources.find(&r);
    if (it != g_sources.end()) it->second->preview = preview;
}

std::unique_ptr<shaders::BackgroundBatch> warm_graph_preview(renderer::Renderer& r, const std::vector<std::shared_ptr<const graph::GpuProgram>>& programs) {
    std::vector<shaders::CompileRequest> requests;
    for (const auto& gp : programs) {
        if (!gp || !gp->ok) continue;
        std::string path, error;
        if (!write_graph_program(*gp, path, error)) { core::emit(core::Severity::Warning, "vfx", error); return {}; }
        for (const char* entry : kGraphEntries) requests.push_back(graph_request(rhi::shader_target(r.device()), path, entry));
    }
    if (requests.empty()) return {};
    return std::make_unique<shaders::BackgroundBatch>(std::move(requests), "VFX Graph preview");
}

// with its programs: ten shaders the driver may have to compile
static std::shared_ptr<void> start_source(renderer::Renderer& r) { return std::make_shared<ParticleSource>(r); }

void attach_renderer(renderer::Renderer& r) {
    const std::lock_guard<std::mutex> lock(g_sources_mutex);
    if (g_sources.contains(&r)) return;
    auto source = std::static_pointer_cast<ParticleSource>(r.take_started(&start_source));
    if (source == nullptr) source = std::make_shared<ParticleSource>(r);
    r.add_procedural_source(source.get());
    g_sources[&r] = std::move(source);
}

bool set_gpu_compaction(renderer::Renderer& r, GpuCompaction mode) {
    const std::lock_guard<std::mutex> lock(g_sources_mutex);
    const auto it = g_sources.find(&r);
    if (it == g_sources.end()) return false;
    it->second->set_compaction(mode);
    return true;
}

bool gpu_simulates(const renderer::Renderer& r) {
    const std::lock_guard<std::mutex> lock(g_sources_mutex);
    const auto it = g_sources.find(&r);
    return it != g_sources.end() && it->second->simulates();
}

bool gpu_compacts(const renderer::Renderer& r) {
    const std::lock_guard<std::mutex> lock(g_sources_mutex);
    const auto it = g_sources.find(&r);
    return it != g_sources.end() && it->second->compacts();
}

ParticleArenaBytes particle_arena_bytes(const renderer::Renderer& r) {
    const std::lock_guard<std::mutex> lock(g_sources_mutex);
    const auto it = g_sources.find(&r);
    return it != g_sources.end() ? it->second->arena_bytes() : ParticleArenaBytes{};
}

void detach_renderer(renderer::Renderer& r) {
    std::shared_ptr<ParticleSource> gone;
    {
        const std::lock_guard<std::mutex> lock(g_sources_mutex);
        const auto it = g_sources.find(&r);
        if (it == g_sources.end()) return;
        gone = std::move(it->second);
        g_sources.erase(it);
    }
    r.remove_procedural_source(gone.get());
}

}  // namespace jage::vfx

namespace jage::vfx {
namespace {
// every renderer draws particles once it is ready (the jage executable links this object whole; hosts call attach_renderer)
void extension(renderer::Renderer& r, bool attach) {
    if (attach) attach_renderer(r);
    else detach_renderer(r);
}
// a Mesh shape's vertices, from the assets a renderer binds
// a binding with the mesh's skin (bind_sample_asset) is kept: the primitive the renderer hands over carries no inverse binds
void shape_mesh_sink(std::uint64_t id, const assets::MeshPrimitive& p) {
    if (const std::shared_ptr<const ShapeMesh> held = shape_mesh(id); held != nullptr && !held->inverse_bind.empty() && held->positions.size() == p.positions.size()) { renew_shape_mesh(id, false); return; }
    bind_shape_mesh(id, shape_mesh_of(p));
}
// shader census: the compute pipelines of vfx_particles.slang, so the list's replay makes them ahead of a first particle
void census(renderer::Renderer& r) {
    r::Device& dev = r.device();
    if (dev.capabilities().backend == r::Backend::Null) return;
    precompile_particle_shaders(dev);
    std::string error;
    for (const char* entry : expands_by_capture(dev) ? std::span<const char* const>(kCaptureEntries) : std::span<const char* const>(kComputeEntries)) {
        Shader sh;
        if (build(dev, entry, sh, error) && sh.pipeline.get().valid()) sh.pipeline.release();
    }
}
// every effect graph below a project folder, leaving out caches, build outputs and dot folders
std::vector<std::string> graph_files(const std::string& root) {
    std::vector<std::string> out, stack{root};
    while (!stack.empty()) {
        const std::string dir = stack.back();
        stack.pop_back();
        std::vector<platform::FileInfo> entries;
        if (!platform::list_directory(dir, entries)) continue;
        for (const platform::FileInfo& e : entries) {
            if (e.link || e.name.empty() || e.name[0] == '.') continue;
            if (e.directory) {
                if (e.name != "cache" && e.name != "builds" && e.name != "bin" && e.name != "obj") stack.push_back(platform::join(dir, e.name));
            } else if (e.name.ends_with(".vfxgraph.json")) {
                out.push_back(platform::join(dir, e.name));
            }
        }
    }
    std::sort(out.begin(), out.end());
    return out;
}
// sub-graphs by a path inside the graph's folder
graph::SubgraphResolver graph_folder_resolver(const std::string& file) {
    auto loaded = std::make_shared<std::map<std::string, std::unique_ptr<graph::Graph>, std::less<>>>();
    const std::string dir(platform::parent_path(file));
    return [loaded, dir](std::string_view reference) -> const graph::Graph* {
        if (reference.empty() || platform::is_absolute(reference) || reference.find("..") != std::string_view::npos) return nullptr;
        if (const auto it = loaded->find(reference); it != loaded->end()) return it->second.get();
        auto g = std::make_unique<graph::Graph>();
        std::string error;
        const graph::Graph* out = graph::load_graph(platform::join(dir, reference), *g, error) ? g.get() : nullptr;
        (*loaded)[std::string(reference)] = out != nullptr ? std::move(g) : nullptr;
        return out;
    };
}
// shader census of the VFX graphs: every system of every graph of the project on the GPU form, both entries (manual 49, "The GPU form")
void graph_census(renderer::Renderer& r) {
    r::Device& dev = r.device();
    if (dev.capabilities().backend == r::Backend::Null || expands_by_capture(dev)) return;
    const std::string root = shaders::project_root();
    if (root.empty()) return;
    for (const std::string& file : graph_files(root)) {
        graph::Graph g;
        std::string error;
        if (!graph::load_graph(file, g, error) || g.kind != graph::GraphKind::Effect) continue;
        graph::Program p;
        graph::CompileOptions options;
        const graph::SubgraphResolver resolver = graph_folder_resolver(file);
        options.subgraphs = &resolver;
        if (!graph::compile(g, options, p)) continue;
        for (std::uint32_t i = 0; i < p.systems.size(); ++i) {
            graph::GpuProgram gp;
            std::string path;
            if (!graph::generate_gpu(g, p, i, gp) || !write_graph_program(gp, path, error)) continue;
            for (const char* entry : kGraphEntries) r.queue_census_shader(graph_request(r::shader_target(dev), path, entry));
        }
    }
}
// shader census of the collision decals: the Screen Space box, whatever the project's decal technique
void decal_census(renderer::Renderer& r) { r.census_queued_decals(); }
[[maybe_unused]] const bool g_extension = (renderer::register_renderer_extension(&extension), renderer::register_renderer_start(&start_source), renderer::register_view_shaders(&view_shaders), renderer::register_shader_census(&census, {"ParticleEmitter", "ParticleEffect", "ParticleRenderer", "TrailRenderer"}),
                                           renderer::register_shader_census(&graph_census, {"ParticleGraph"}), renderer::register_shader_census(&decal_census, {"ParticleCollisionDecal"}), renderer::register_mesh_primitive_sink(&shape_mesh_sink), true);
}  // namespace
}  // namespace jage::vfx
