#pragma once
#include <cstdint>
#include <functional>
#include <memory>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "jage/core/json.hpp"
#include "jage/core/lifetime.hpp"
#include "jage/rhi/rhi.hpp"

namespace jage::rendergraph {

// The render graph: the only interface pass code sees; `frame_data` is what the frame debugger draws.

struct ResourceId { std::uint32_t index = 0xFFFFFFFFu; [[nodiscard]] constexpr bool valid() const noexcept { return index != 0xFFFFFFFFu; } };
using TextureId = ResourceId;
using BufferId = ResourceId;

enum class Access : std::uint8_t { ShaderRead, ShaderWrite, RenderTarget, DepthWrite, DepthRead, CopySource, CopyDest, IndirectArgument, Present };

// `range`: the mips and layers of a texture the pass uses (a storage write of one mip, a read of the one before); the default is all of it.
struct ResourceUse { ResourceId resource; Access access = Access::ShaderRead; rhi::TextureRange range{}; };

struct PassAttachment {
    TextureId texture;
    TextureId resolve;   // optional: the single-sample texture an MSAA attachment resolves into
    rhi::LoadOp load = rhi::LoadOp::Clear;
    rhi::StoreOp store = rhi::StoreOp::Store;
    float clear[4] = {0, 0, 0, 1};
    std::uint32_t mip = 0, layer = 0;
};
struct PassDepth {
    TextureId texture;
    rhi::LoadOp load = rhi::LoadOp::Clear;
    rhi::StoreOp store = rhi::StoreOp::Store;
    float clear_depth = 1.0f;
    bool read_only = false;
    TextureId resolve{};  // rhi::DepthAttachment::resolve
    rhi::DepthResolve resolve_mode = rhi::DepthResolve::Farthest;
};

class Graph;
struct PassContext {
    Graph& graph;
    rhi::Device& device;
    rhi::CommandList& list;
    std::uint32_t pass_index;
    // The physical handles of the pass's declared resources.
    [[nodiscard]] rhi::TextureHandle texture(TextureId id) const noexcept;
    [[nodiscard]] rhi::BufferHandle buffer(BufferId id) const noexcept;
};

using PassFn = std::function<void(PassContext&)>;

struct PassDesc {
    std::string_view name;
    rhi::QueueType queue = rhi::QueueType::Graphics;
    std::vector<ResourceUse> reads;    // ShaderRead, DepthRead, CopySource, IndirectArgument
    std::vector<ResourceUse> writes;   // ShaderWrite, CopyDest; RenderTarget only in a pass without attachments, which opens its own render pass
    std::vector<PassAttachment> colors;
    PassDepth depth;
    bool side_effects = false;         // never culled (present, readback, debug output)
    // An empty pass that loads its one colour attachment only to resolve it: compile folds it into the pass before it (manual 09, "Resolve folding")
    bool resolve_only = false;
    PassFn execute;
    PassFn prologue, epilogue;         // recorded in the pass's command list before its render or compute pass opens and after it closes
};

struct PassStats { std::string name; rhi::QueueType queue; bool culled; std::uint32_t batch; std::uint32_t wave; std::uint64_t gpu_ns; std::uint32_t barriers; std::uint64_t beside_ns = 0; };
struct ResourceStats {
    std::string name;
    bool transient;
    bool texture;
    std::uint32_t physical;
    std::uint32_t first_pass, last_pass;
    bool culled;
    bool attachment_only = false;  // an attachment of one pass, never loaded or stored: TextureUsage::Transient where the device has it (manual 09)
};
struct BatchStats { rhi::QueueType queue; std::uint32_t first_pass, pass_count; bool waits_other_queue; };
struct FrameTime { std::uint64_t frame, ns; };
struct PassTime { std::string name; std::uint64_t gpu_ns; std::uint64_t begin_ns; std::uint64_t beside_ns = 0; };  // begin: from the frame's first timestamp; passes may overlap
// gpu_ns: the time of the pass of the same name and occurrence in frame `timed_frame`, whose passes `timed` lists (manual 09); beside_ns: the part of it an earlier frame still ran in.
struct FrameData {
    std::uint64_t frame = 0, timed_frame = 0;
    std::vector<PassTime> timed;
    std::vector<PassStats> passes;
    std::vector<ResourceStats> resources;
    std::vector<BatchStats> batches;
    std::uint32_t transient_count = 0, physical_count = 0, barrier_count = 0, culled_count = 0;
    std::uint64_t gpu_frame = 0, gpu_frame_ns = 0;  // graph frame of this reading, valid when gpu_frame_ns is nonzero (manual 09, "Frame GPU time")
    std::uint64_t gpu_pending_from = 0;  // no earlier graph frame can still report a time
    std::uint64_t gpu_own_ns = 0;    // the GPU time of `timed`: time two of its passes share counts once, and what an earlier frame still ran in not at all
    std::uint32_t folded_count = 0;  // resolve-only passes whose resolve the pass before them took (culled_count counts them too)
    std::uint32_t dropped_loads = 0;  // attachments a pass loads although the pass before them left them with StoreOp::DontCare: undefined contents
    [[nodiscard]] core::json::Value to_json() const;
};

// Whether a graph takes GPU timestamps (manual 09, "GPU times"): Auto while a profiler consumer is attached, On always (benches and tests that
// read PassStats::gpu_ns), Off never.
enum class GpuTiming : std::uint8_t { Auto, On, Off };

class Graph {
public:
    explicit Graph(rhi::Device& device);
    ~Graph();
    Graph(const Graph&) = delete;
    Graph& operator=(const Graph&) = delete;

    // Declaration, once per frame between `begin` and `compile`.
    void begin();
    [[nodiscard]] std::uint64_t declaration() const noexcept;  // unique to each `begin` in the process: ids of another declaration name nothing in this one
    [[nodiscard]] TextureId create_texture(const rhi::TextureDesc& desc);                 // transient: aliased from the frame heap
    [[nodiscard]] BufferId create_buffer(const rhi::BufferDesc& desc);
    [[nodiscard]] TextureId import_texture(rhi::TextureHandle handle, rhi::ResourceState state, std::string_view name = {});
    [[nodiscard]] BufferId import_buffer(rhi::BufferHandle handle, rhi::ResourceState state, std::string_view name = {});
    [[nodiscard]] std::uint32_t add_pass(PassDesc desc);
    void export_resource(ResourceId id, rhi::ResourceState final_state = rhi::ResourceState::Common);  // kept alive; its last surviving user leaves it in `final_state`, without one it keeps its imported state
    // After submission `execute` updates the owner's state note for any surviving use and calls `on_write` for a surviving write.
    void export_resource(ResourceId id, rhi::ResourceState final_state, rhi::ResourceState& note, std::function<void()> on_write = {});
    // Work outside the graph it depends on: every other queue's first batch waits for `value` on `signaling` (GPU side).
    void wait_for(rhi::QueueType signaling, std::uint64_t value);
    // Independent work on external resources, once at the head of the first graphics batch. A refused submit reports zero.
    using GraphicsReceipt = std::function<void(std::uint64_t)>;
    using GraphicsPrefix = std::function<GraphicsReceipt(rhi::CommandList&)>;
    void prepend_graphics(GraphicsPrefix record);
    [[nodiscard]] std::uint64_t submitted(rhi::QueueType queue) const noexcept;  // the last value the last execute signalled on a queue, 0 none
    [[nodiscard]] std::uint64_t waited(rhi::QueueType waiting, rhi::QueueType signaling) const noexcept;  // the wait_for value the last execute encoded on `waiting`, 0 none

    // Compilation and execution.
    void on_compile_failure(std::function<void()> notify);  // once on the compiling thread if this declaration fails
    [[nodiscard]] bool compile();
    void execute();
    [[nodiscard]] const FrameData& frame_data() const noexcept JAGE_LIFETIMEBOUND { return data_; }
    [[nodiscard]] rhi::TextureDesc texture_desc(TextureId id) const noexcept;  // as created or imported, without its name
    [[nodiscard]] rhi::TextureHandle physical_texture(TextureId id) const noexcept;
    [[nodiscard]] rhi::BufferHandle physical_buffer(BufferId id) const noexcept;
    [[nodiscard]] rhi::ResourceState final_state(ResourceId id) const noexcept;  // after execute, for imported resources

    void set_gpu_timing(GpuTiming timing) noexcept;
    // The frame's GPU time without per-pass timestamps: the device's command-buffer span, else one timestamp pair (manual 09, "Frame GPU time")
    void set_frame_timer(bool on) noexcept;
    // After the device is idle, take the remaining frame times in order. Does not wait or submit work.
    [[nodiscard]] std::vector<FrameTime> drain_frame_times();
    [[nodiscard]] GpuTiming gpu_timing() const noexcept { return timing_; }
    // Resolve folding (PassDesc::resolve_only), on by default; off keeps every resolve-only pass (the tests' reference)
    void set_fold_resolves(bool on) noexcept { fold_resolves_ = on; }
    [[nodiscard]] bool fold_resolves() const noexcept { return fold_resolves_; }

    // The next `idle_frames` + 1 compiles return a physical resource unused for `idle_frames` frames (else 120): after a tier change.
    void trim(std::uint32_t idle_frames) noexcept;
    // The frames an unused physical resource waits at the next compile: what a resource kept beside the heap follows.
    [[nodiscard]] std::uint32_t idle_frames() const noexcept;
    // Immediately releases frame-heap physical resources not used by the last compiled frame, keeping active targets resident.
    void release_idle() noexcept;
    // Every transient goes back now, between two frames: a graph nobody compiles for a while (a hidden view). The next compile makes what it needs.
    void empty_heap() noexcept;
    // A frame that does not compile this graph: its transients age as in a compile that uses none of them.
    void rest() noexcept;
    // Frees the whole frame heap of an executed graph; the next compile allocates it again.
    void release_transients() noexcept;
    // Releases the frame heap and command lists (called by the destructor).
    void release();

private:
    [[nodiscard]] bool compile_passes();
    struct Impl;
    std::unique_ptr<Impl> impl_;
    FrameData data_;
    GpuTiming timing_ = GpuTiming::Auto;
    bool frame_timer_ = false;
    bool fold_resolves_ = true;
    friend struct PassContext;
};

// The test graph shared by the tests, the probe and `jage graph-test`.
struct TestGraphResult {
    bool compiled = false;
    FrameData data;
    std::vector<std::uint8_t> image;  // the exported 64x64 RGBA target after execute
    std::string error;
};
[[nodiscard]] TestGraphResult run_test_graph(rhi::Device& device, bool execute);

}  // namespace jage::rendergraph
