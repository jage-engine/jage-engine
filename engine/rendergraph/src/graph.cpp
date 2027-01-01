#include "jage/rendergraph/graph.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <map>
#include <memory>
#include <cstdlib>
#include <cstring>

#include "jage/core/diagnostics.hpp"
#include "jage/core/profiler.hpp"
#include "jage/core/profile_stream.hpp"
#include "jage/jobs/jobs.hpp"
#include "jage/rhi/gpu_runs.hpp"

namespace jage::rendergraph {
namespace {

constexpr std::uint32_t kHeapIdleFrames = 120;  // frames a physical resource waits unused before it goes back to the device

// Compute and copy lists cannot record graphics states (D3D12); a copy pass takes and returns resources in Common.
bool queue_can_transition(rhi::QueueType q, rhi::ResourceState s) {
    using S = rhi::ResourceState;
    if (q == rhi::QueueType::Graphics || s == S::Undefined || s == S::Common) return true;
    return q == rhi::QueueType::Compute && (s == S::CopySource || s == S::CopyDest || s == S::ShaderWrite || s == S::IndirectArgument);
}

rhi::ResourceState state_of(Access a) {
    switch (a) {
        case Access::ShaderRead: return rhi::ResourceState::ShaderRead;
        case Access::ShaderWrite: return rhi::ResourceState::ShaderWrite;
        case Access::RenderTarget: return rhi::ResourceState::RenderTarget;
        case Access::DepthWrite: return rhi::ResourceState::DepthWrite;
        case Access::DepthRead: return rhi::ResourceState::DepthRead;
        case Access::CopySource: return rhi::ResourceState::CopySource;
        case Access::CopyDest: return rhi::ResourceState::CopyDest;
        case Access::IndirectArgument: return rhi::ResourceState::IndirectArgument;
        case Access::Present: return rhi::ResourceState::Present;
    }
    return rhi::ResourceState::Common;
}
// A pass without attachments that writes a texture as a render target records its own render pass (rhi convert_external_image).
bool opens_own_pass(const PassDesc& d) {
    return d.colors.empty() && !d.depth.texture.valid() && std::any_of(d.writes.begin(), d.writes.end(), [](const ResourceUse& u) { return u.access == Access::RenderTarget; });
}
// A pass whose every use is a copy records its copies bare on any queue: a copy may not run inside a compute pass.
bool copies_only(const PassDesc& d) {
    const auto copy = [](const ResourceUse& u) { return u.access == Access::CopySource || u.access == Access::CopyDest; };
    return !(d.reads.empty() && d.writes.empty()) && std::all_of(d.reads.begin(), d.reads.end(), copy) && std::all_of(d.writes.begin(), d.writes.end(), copy);
}
bool is_write(Access a) { return a == Access::ShaderWrite || a == Access::RenderTarget || a == Access::DepthWrite || a == Access::CopyDest; }
bool is_write_state(rhi::ResourceState s) { return s == rhi::ResourceState::ShaderWrite || s == rhi::ResourceState::CopyDest; }

bool same_desc(const rhi::TextureDesc& a, const rhi::TextureDesc& b) {
    return a.type == b.type && a.format == b.format && a.width == b.width && a.height == b.height && a.depth == b.depth && a.mips == b.mips && a.layers == b.layers && a.samples == b.samples && a.usage == b.usage;
}
bool same_desc(const rhi::BufferDesc& a, const rhi::BufferDesc& b) { return a.size == b.size && a.usage == b.usage && a.memory == b.memory; }

// A texture's state: one for all of it, or one per subresource (layer * mips + mip) while its parts differ.
struct States {
    rhi::ResourceState uniform = rhi::ResourceState::Common;
    std::vector<rhi::ResourceState> sub;
};
std::uint32_t layers_of(const rhi::TextureDesc& d) { return d.type == rhi::TextureType::Texture3D ? 1u : std::max(1u, d.layers) * (d.type == rhi::TextureType::TextureCube ? 6u : 1u); }
// The range with kRemaining resolved and clamped into the texture.
rhi::TextureRange clamp_range(const rhi::TextureDesc& d, const rhi::TextureRange& in) {
    const std::uint32_t mips = std::max(1u, d.mips), layers = layers_of(d);
    rhi::TextureRange r;
    r.mip = std::min(in.mip, mips - 1);
    r.layer = std::min(in.layer, layers - 1);
    r.mips = std::min(in.mips, mips - r.mip);
    r.layers = std::min(in.layers, layers - r.layer);
    return r;
}
// Whether a declared range lies inside the texture (kRemaining reaches its end).
bool range_inside(const rhi::TextureDesc& d, const rhi::TextureRange& in) {
    const std::uint32_t mips = std::max(1u, d.mips), layers = layers_of(d);
    if (in.mip >= mips || in.layer >= layers) return false;
    return (in.mips == rhi::kRemaining || (in.mips > 0 && in.mips <= mips - in.mip)) && (in.layers == rhi::kRemaining || (in.layers > 0 && in.layers <= layers - in.layer));
}
// Whether two ranges of a texture share a subresource.
bool ranges_meet(const rhi::TextureDesc& d, const rhi::TextureRange& a, const rhi::TextureRange& b) {
    const rhi::TextureRange x = clamp_range(d, a), y = clamp_range(d, b);
    return x.mip < y.mip + y.mips && y.mip < x.mip + x.mips && x.layer < y.layer + y.layers && y.layer < x.layer + x.layers;
}
// Moves `range` of a texture to `want` and appends the barriers it needs; a ShaderWrite keeps ordering writes. Returns their count.
std::uint32_t transition(States& st, const rhi::TextureDesc& d, rhi::TextureHandle h, const rhi::TextureRange& range, rhi::ResourceState want, std::vector<rhi::TextureBarrier>& out) {
    const std::uint32_t mips = std::max(1u, d.mips), layers = layers_of(d);
    const rhi::TextureRange r = clamp_range(d, range);
    const bool whole = r.mip == 0 && r.layer == 0 && r.mips == mips && r.layers == layers;
    const bool needed_when_equal = want == rhi::ResourceState::ShaderWrite;
    if (st.sub.empty()) {
        if (st.uniform == want && !needed_when_equal) return 0;
        if (whole) { out.push_back(rhi::TextureBarrier{h, st.uniform, want}); st.uniform = want; return 1; }
        st.sub.assign(static_cast<std::size_t>(mips) * layers, st.uniform);
    }
    std::uint32_t n = 0;
    const std::size_t first = out.size();
    for (std::uint32_t m = r.mip; m < r.mip + r.mips; ++m) {
        const rhi::ResourceState s0 = st.sub[static_cast<std::size_t>(r.layer) * mips + m];
        bool same = true;
        for (std::uint32_t l = r.layer; l < r.layer + r.layers; ++l) same = same && st.sub[static_cast<std::size_t>(l) * mips + m] == s0;
        for (std::uint32_t l = r.layer; l < r.layer + r.layers; ++l) {
            rhi::ResourceState& s = st.sub[static_cast<std::size_t>(l) * mips + m];
            const rhi::ResourceState before = s;
            s = want;
            if (before == want && !needed_when_equal) continue;
            if (same && l != r.layer) continue;
            const rhi::TextureRange one{m, 1, same ? r.layer : l, same ? r.layers : 1};
            rhi::TextureBarrier* prev = out.size() > first ? &out.back() : nullptr;
            if (prev != nullptr && prev->before == before && prev->range.layer == one.layer && prev->range.layers == one.layers && prev->range.mip + prev->range.mips == m) { ++prev->range.mips; continue; }
            out.push_back(rhi::TextureBarrier{h, before, want, one});
            ++n;
        }
    }
    if (std::all_of(st.sub.begin(), st.sub.end(), [&](rhi::ResourceState s) { return s == st.sub.front(); })) { st.uniform = st.sub.front(); st.sub.clear(); }
    for (std::size_t i = first; i < out.size(); ++i) if (out[i].range.mip == 0 && out[i].range.layer == 0 && out[i].range.mips == mips && out[i].range.layers == layers) out[i].range = {};
    return n;
}

}  // namespace

struct Graph::Impl {
    rhi::Device& device;
    struct Resource {
        std::string name;
        bool texture = true, transient = true;
        rhi::TextureDesc tdesc;
        rhi::BufferDesc bdesc;
        rhi::TextureHandle th;     // imported or assigned physical
        rhi::BufferHandle bh;
        rhi::ResourceState state = rhi::ResourceState::Common;  // initial (imported) and running state during compile, all of a texture
        std::vector<rhi::ResourceState> sub;  // a texture's per-subresource states while they differ during compile
        rhi::ResourceState last_state = rhi::ResourceState::Common;
        std::uint32_t last_user = 0xFFFFFFFFu;  // during compile: the latest pass that used it so far
        bool exported = false;
        rhi::ResourceState export_state = rhi::ResourceState::Common;
        std::uint32_t first = 0xFFFFFFFFu, last = 0;
        std::uint32_t physical = 0xFFFFFFFFu;
        bool culled = true;
        bool attachment_only = false;  // every use an attachment of one pass, neither loaded nor stored
    };
    struct Use { std::uint32_t resource; Access access; rhi::TextureRange range{}; };
    struct Pass {
        PassDesc desc;
        std::string name;
        std::vector<Use> uses;
        bool culled = false;
        bool folded = false;  // a resolve-only pass whose resolve the pass before it took
        std::uint32_t batch = 0;
        std::uint32_t wave = 0;
        std::vector<rhi::TextureBarrier> tbarriers;
        std::vector<rhi::BufferBarrier> bbarriers;
        std::vector<rhi::TextureBarrier> post_tbarriers;  // after the pass: transitions hoisted out of a later compute or copy pass
        std::vector<rhi::BufferBarrier> post_bbarriers;
        std::vector<std::uint32_t> hoisted_into;           // graphics passes that carry a transition of this pass
        std::vector<std::uint32_t> changes;                // resources this pass writes or transitions, its hoisted and final transitions included
        rhi::QueueType queue = rhi::QueueType::Graphics;   // desc.queue, or graphics when a transition forces it
        rhi::CommandList* list = nullptr;
    };
    static constexpr std::uint32_t kNoPass = 0xFFFFFFFFu;
    struct Batch {
        rhi::QueueType queue;
        std::vector<std::uint32_t> passes;
        std::vector<std::uint32_t> in_degree;
        std::vector<std::uint32_t> succ_offset;
        std::vector<std::uint32_t> succ_list;
        std::vector<std::uint32_t> roots;
        std::uint64_t wait_value[3] = {};
        bool waits = false;
        std::uint64_t prior_value[3] = {};
    };
    struct PhysicalKey {
        bool texture = false;
        std::uint32_t index = 0, generation = 0;
        bool operator==(const PhysicalKey&) const noexcept = default;
    };
    struct PhysicalState {
        PhysicalKey key;
        std::uint32_t last_writer = kNoPass;
        std::uint32_t readers_head = kNoPass;
    };
    struct ReaderNode {
        std::uint32_t local_pass = 0;
        std::uint32_t next = kNoPass;
    };
    struct DagEdge {
        std::uint32_t from = 0, to = 0;
    };
    struct TouchedPhysical {
        PhysicalKey key;
        bool mutates = false;
    };
    std::vector<PhysicalState> dag_state_scratch;
    std::vector<ReaderNode> dag_readers_scratch;
    std::vector<TouchedPhysical> dag_touched_scratch;
    std::vector<std::uint32_t> dag_preds_scratch;
    std::vector<DagEdge> dag_edges_scratch;
    std::vector<std::uint32_t> dag_out_scratch;
    std::vector<std::uint32_t> dag_height_scratch;
    // the frame heap: physical resources reused across frames, keyed by desc
    struct Physical { bool texture = true; rhi::TextureDesc tdesc; rhi::BufferDesc bdesc; rhi::TextureHandle th; rhi::BufferHandle bh; std::uint32_t last_use = 0; bool used = false; rhi::ResourceState state = rhi::ResourceState::Common; std::vector<rhi::ResourceState> sub; std::string name; std::uint32_t idle = 0; bool released = false; std::uint64_t use_value[3] = {}; };
    // use_value: per queue the fence value of the latest batch that used the physical resource, in any frame
    std::vector<Resource> resources;
    std::vector<Pass> passes;
    std::vector<Batch> batches;
    std::vector<Physical> heap;
    std::uint32_t idle_limit = kHeapIdleFrames, trim_left = 0;  // trim(): a shorter limit for the frames after an explicit switch
    void give_back(Physical& p) noexcept {
        if (p.texture) device.destroy(p.th); else device.destroy(p.bh);
        p.th = {};
        p.bh = {};
        p.released = true;
    }
    std::vector<rhi::CommandList*> lists[3];
    std::vector<GraphicsPrefix> prefixes;
    std::vector<std::function<void()>> compile_failures;
    struct StateNote { rhi::ResourceState* note; std::uint32_t resource; std::function<void()> on_write; };
    std::vector<StateNote> state_notes;
    std::size_t lists_used[3] = {};
    std::vector<rhi::QueryPoolHandle> timestamps;  // one pool per frame in flight; the pool of this frame index was written frames_in_flight frames ago and is complete
    std::uint32_t timestamp_capacity = 0;
    bool timing = false;                // this frame takes timestamps (GpuTiming)
    std::uint64_t timing_epoch = 0;     // the frame the pools were made in
    std::vector<PassTime> last_timed;  // the passes and GPU times of the frame the last resolved pool belongs to
    std::uint64_t last_own_ns = 0;
    std::uint64_t last_timed_frame = 0;
    std::vector<std::vector<std::string>> slot_names;  // per pool the names of the passes that wrote it
    std::vector<core::Nanoseconds> slot_submit;
    std::vector<std::uint64_t> slot_frame, slot_device_frame;  // per pool the graph's and the device's frame that wrote it
    std::uint64_t passes_end = 0, timer_end = 0;  // where the device has no span: the newest end stamp the passes' and the frame timer's reading saw
    // The device span outlives the in-flight slot. Timestamp pairs stay with their pools.
    struct FrameSlot { std::uint64_t device_frame = 0; std::uint32_t first = 0, last = 0; bool recorded = false; };
    std::vector<FrameSlot> frame_slots;
    std::vector<rhi::QueryPoolHandle> frame_pools;
    std::uint64_t frame_epoch = 0, next_time = 0;
    bool read_span(FrameTime& time, bool idle) {
        const auto now = device.frame_index();
        const auto lag = std::max(1u, device.frames_in_flight());
        while (next_time < frame) {
            const FrameSlot& slot = frame_slots[next_time % frame_slots.size()];
            if (slot.recorded) {
                if (!idle && now < slot.device_frame + lag) return false;
                std::uint64_t ns = 0;
                if (device.frame_gpu_span(slot.device_frame, ns)) {
                    time = {next_time++, ns};
                    return true;
                }
                if (!idle && now < slot.device_frame + rhi::FrameRuns::kReadable && !device.frame_gpu_span_empty(slot.device_frame)) return false;
            }
            ++next_time;
        }
        return false;
    }
    std::uint64_t submitted[3] = {};
    std::uint64_t external_wait[3] = {};  // wait_for: per signalling queue
    std::uint64_t external_encoded[3][3] = {};  // the external waits the last execute encoded: [waiting][signalling]
    bool compiled = false, declaring = false, span_consumer = false;
    std::uint64_t declaration = 0;
    std::uint64_t frame = 0;

    explicit Impl(rhi::Device& d) : device(d) {}

    void set_span_consumer(bool want) noexcept {
        if (want == span_consumer) return;
        span_consumer = want;
        device.set_frame_gpu_span_enabled(want);
    }

    rhi::CommandList* list_for(rhi::QueueType q, std::string_view name) {
        const int qi = static_cast<int>(q);
        if (lists_used[qi] == lists[qi].size()) {
            rhi::CommandList* l = device.create_command_list(q, name);
            if (l == nullptr) return nullptr;
            lists[qi].push_back(l);
            return lists[qi][lists_used[qi]++];
        }
        rhi::CommandList* l = lists[qi][lists_used[qi]++];
        l->set_name(name);
        return l;
    }
};

Graph::Graph(rhi::Device& device) : impl_(std::make_unique<Impl>(device)) {}
Graph::~Graph() { release(); }

void Graph::trim(std::uint32_t idle_frames) noexcept {
    impl_->idle_limit = std::min(idle_frames, kHeapIdleFrames);
    impl_->trim_left = impl_->idle_limit + 1;
}

std::uint32_t Graph::idle_frames() const noexcept { return impl_ != nullptr ? impl_->idle_limit : kHeapIdleFrames; }

void Graph::release_idle() noexcept {
    if (impl_ == nullptr || impl_->declaring) return;
    for (Impl::Physical& p : impl_->heap) {
        if (!p.released && !p.used) impl_->give_back(p);
    }
}

void Graph::empty_heap() noexcept {
    for (const Impl::Physical& p : impl_->heap) { if (p.released) continue; if (p.texture) impl_->device.destroy(p.th); else impl_->device.destroy(p.bh); }
    impl_->heap.clear();
}

void Graph::rest() noexcept {
    if (impl_ == nullptr || impl_->declaring) return;
    for (Impl::Physical& p : impl_->heap) {
        p.used = false;
        if (!p.released && ++p.idle > impl_->idle_limit) impl_->give_back(p);
    }
}

void Graph::release_transients() noexcept {
    if (impl_ == nullptr || impl_->declaring) return;
    for (Impl::Physical& p : impl_->heap) p.used = false;
    release_idle();
}

void Graph::set_gpu_timing(GpuTiming timing) noexcept {
    timing_ = timing;
    if (impl_ != nullptr) impl_->set_span_consumer(frame_timer_ || timing_ == GpuTiming::On);
}

void Graph::set_frame_timer(bool on) noexcept {
    frame_timer_ = on;
    if (impl_ != nullptr) impl_->set_span_consumer(frame_timer_ || timing_ == GpuTiming::On);
}

void Graph::release() {
    if (impl_ == nullptr) return;
    impl_->prefixes.clear();
    impl_->compile_failures.clear();
    impl_->state_notes.clear();
    impl_->set_span_consumer(false);
    for (int q = 0; q < 3; ++q) { for (rhi::CommandList* l : impl_->lists[q]) impl_->device.destroy_command_list(l); impl_->lists[q].clear(); }
    empty_heap();
    for (rhi::QueryPoolHandle& t : impl_->timestamps) if (t.valid()) impl_->device.destroy(t);
    impl_->timestamps.clear();
    for (rhi::QueryPoolHandle& t : impl_->frame_pools) if (t.valid()) impl_->device.destroy(t);
    impl_->frame_pools.clear();
    impl_->frame_slots.clear();
    impl_->next_time = impl_->frame;
}

std::uint64_t Graph::declaration() const noexcept { return impl_->declaration; }

namespace {
std::atomic<std::uint64_t> g_declarations{0};
}  // namespace

void Graph::begin() {
    impl_->declaration = g_declarations.fetch_add(1, std::memory_order_relaxed) + 1;
    impl_->resources.clear();
    impl_->passes.clear();
    impl_->prefixes.clear();
    impl_->compile_failures.clear();
    impl_->state_notes.clear();
    impl_->batches.clear();
    impl_->compiled = false;
    impl_->declaring = true;
    for (int q = 0; q < 3; ++q) { impl_->lists_used[q] = 0; impl_->external_wait[q] = 0; impl_->submitted[q] = 0; }
}

void Graph::prepend_graphics(GraphicsPrefix record) {
    if (record && impl_->declaring) impl_->prefixes.push_back(std::move(record));
}

void Graph::wait_for(rhi::QueueType signaling, std::uint64_t value) { std::uint64_t& w = impl_->external_wait[static_cast<int>(signaling)]; w = std::max(w, value); }
std::uint64_t Graph::submitted(rhi::QueueType queue) const noexcept { return impl_->submitted[static_cast<int>(queue)]; }
std::uint64_t Graph::waited(rhi::QueueType waiting, rhi::QueueType signaling) const noexcept { return impl_->external_encoded[static_cast<int>(waiting)][static_cast<int>(signaling)]; }

TextureId Graph::create_texture(const rhi::TextureDesc& desc) {
    Impl::Resource r;
    r.name = std::string(desc.name);
    r.texture = true;
    r.tdesc = desc;
    r.tdesc.name = {};
    impl_->resources.push_back(std::move(r));
    return TextureId{static_cast<std::uint32_t>(impl_->resources.size() - 1)};
}
BufferId Graph::create_buffer(const rhi::BufferDesc& desc) {
    Impl::Resource r;
    r.name = std::string(desc.name);
    r.texture = false;
    r.bdesc = desc;
    r.bdesc.name = {};
    impl_->resources.push_back(std::move(r));
    return BufferId{static_cast<std::uint32_t>(impl_->resources.size() - 1)};
}
TextureId Graph::import_texture(rhi::TextureHandle handle, rhi::ResourceState state, std::string_view name) {
    Impl::Resource r;
    r.name = std::string(name);
    r.texture = true;
    r.transient = false;
    r.th = handle;
    r.tdesc = impl_->device.texture_desc(handle);
    r.tdesc.name = {};
    r.state = state;
    impl_->resources.push_back(std::move(r));
    return TextureId{static_cast<std::uint32_t>(impl_->resources.size() - 1)};
}
BufferId Graph::import_buffer(rhi::BufferHandle handle, rhi::ResourceState state, std::string_view name) {
    Impl::Resource r;
    r.name = std::string(name);
    r.texture = false;
    r.transient = false;
    r.bh = handle;
    r.bdesc.size = impl_->device.buffer_size(handle);
    r.state = state;
    impl_->resources.push_back(std::move(r));
    return BufferId{static_cast<std::uint32_t>(impl_->resources.size() - 1)};
}

std::uint32_t Graph::add_pass(PassDesc desc) {
    Impl::Pass p;
    p.name = std::string(desc.name);
    for (const ResourceUse& u : desc.reads) if (u.resource.valid()) p.uses.push_back({u.resource.index, u.access, u.range});
    for (const ResourceUse& u : desc.writes) if (u.resource.valid()) p.uses.push_back({u.resource.index, u.access, u.range});
    // a colour attachment uses its mip and layer, a resolve target mip 0 of layer 0, where every backend resolves
    for (const PassAttachment& a : desc.colors) {
        // a 3D texture's attachment layer is a depth slice of its one layer
        const bool volume = a.texture.valid() && a.texture.index < impl_->resources.size() && impl_->resources[a.texture.index].tdesc.type == rhi::TextureType::Texture3D;
        if (a.texture.valid()) p.uses.push_back({a.texture.index, Access::RenderTarget, rhi::TextureRange{a.mip, 1, volume ? 0u : a.layer, 1}});
        if (a.resolve.valid()) p.uses.push_back({a.resolve.index, Access::RenderTarget, rhi::TextureRange{0, 1, 0, 1}});
    }
    if (desc.depth.texture.valid()) p.uses.push_back({desc.depth.texture.index, desc.depth.read_only ? Access::DepthRead : Access::DepthWrite});
    if (desc.depth.resolve.valid()) p.uses.push_back({desc.depth.resolve.index, Access::DepthWrite});
    p.desc = std::move(desc);
    p.desc.name = {};
    impl_->passes.push_back(std::move(p));
    return static_cast<std::uint32_t>(impl_->passes.size() - 1);
}

void Graph::export_resource(ResourceId id, rhi::ResourceState final_state) {
    if (!id.valid() || id.index >= impl_->resources.size()) return;
    impl_->resources[id.index].exported = true;
    impl_->resources[id.index].export_state = final_state;
}

void Graph::export_resource(ResourceId id, rhi::ResourceState final_state, rhi::ResourceState& note, std::function<void()> on_write) {
    export_resource(id, final_state);
    if (id.valid() && id.index < impl_->resources.size() && impl_->declaring) impl_->state_notes.push_back({&note, id.index, std::move(on_write)});
}

void Graph::on_compile_failure(std::function<void()> notify) {
    if (notify && impl_->declaring) impl_->compile_failures.push_back(std::move(notify));
}

bool Graph::compile() {
    JAGE_PROFILE_ZONE("compile", "rendergraph");
    const bool ok = compile_passes();
    if (!ok) {
        const auto callbacks = std::move(impl_->compile_failures);
        for (const auto& notify : callbacks) notify();
    } else impl_->compile_failures.clear();
    return ok;
}

bool Graph::compile_passes() {
    Impl& g = *impl_;
    if (g.passes.empty()) { core::emit(core::Severity::Warning, "rendergraph", "compile: no passes"); return false; }
    // validation: every use names a declared resource; reads refer to something written before or imported
    std::vector<bool> written(g.resources.size(), false);
    for (std::size_t r = 0; r < g.resources.size(); ++r) written[r] = !g.resources[r].transient;
    for (std::size_t i = 0; i < g.passes.size(); ++i) {
        for (const Impl::Use& u : g.passes[i].uses) {
            if (u.resource >= g.resources.size()) { core::emit(core::Severity::Error, "rendergraph", "compile: a pass names an undeclared resource"); return false; }
            if (!is_write(u.access) && !written[u.resource]) { core::emit(core::Severity::Error, "rendergraph", "compile: a pass reads a transient resource no earlier pass wrote"); return false; }
            if (const Impl::Resource& res = g.resources[u.resource]; res.texture && !range_inside(res.tdesc, u.range)) {
                core::emit(core::Severity::Error, "rendergraph", "compile: the pass " + g.passes[i].name + " uses a range that leaves the texture " + res.name);
                return false;
            }
        }
        // a read of what the pass renders into is a feedback loop: its colour attachments, their resolve targets, a depth it writes
        const PassDesc& pd = g.passes[i].desc;
        for (const ResourceUse& u : pd.reads) {
            if (!u.resource.valid() || u.resource.index >= g.resources.size() || !g.resources[u.resource.index].texture) continue;
            const Impl::Resource& res = g.resources[u.resource.index];
            const bool volume = res.tdesc.type == rhi::TextureType::Texture3D;
            bool own = pd.depth.texture.valid() && pd.depth.texture.index == u.resource.index && !pd.depth.read_only;
            if (pd.depth.resolve.valid() && pd.depth.resolve.index == u.resource.index) own = true;
            for (const PassAttachment& a : pd.colors) {
                if (a.texture.valid() && a.texture.index == u.resource.index && ranges_meet(res.tdesc, u.range, rhi::TextureRange{a.mip, 1, volume ? 0u : a.layer, 1})) own = true;
                if (a.resolve.valid() && a.resolve.index == u.resource.index && ranges_meet(res.tdesc, u.range, rhi::TextureRange{0, 1, 0, 1})) own = true;
            }
            if (own) {
                core::emit(core::Severity::Error, "rendergraph", "compile: the pass " + g.passes[i].name + " reads " + res.name + ", which it renders into (manual 09, \"Feedback loops\")");
                return false;
            }
        }
        for (const Impl::Use& u : g.passes[i].uses) if (is_write(u.access)) written[u.resource] = true;
    }
    // Resolve folding: a resolve-only pass hands its resolve to the last pass before it that touches its attachment or its resolve
    // target, when that pass draws into the same attachment and stores it; the samples then go through memory once less.
    for (std::size_t i = 0; i < g.passes.size() && fold_resolves_; ++i) {
        Impl::Pass& p = g.passes[i];
        if (!p.desc.resolve_only || p.desc.colors.size() != 1 || p.desc.depth.texture.valid() || !p.desc.reads.empty() || !p.desc.writes.empty()) continue;
        const PassAttachment a = p.desc.colors[0];
        if (!a.texture.valid() || !a.resolve.valid() || a.load != rhi::LoadOp::Load) continue;
        for (std::size_t k = i; k-- > 0;) {
            Impl::Pass& q = g.passes[k];
            if (q.folded) continue;
            const bool touches = std::any_of(q.uses.begin(), q.uses.end(), [&](const Impl::Use& u) { return u.resource == a.texture.index || u.resource == a.resolve.index; });
            if (!touches) continue;
            const bool resolve_used = std::any_of(q.uses.begin(), q.uses.end(), [&](const Impl::Use& u) { return u.resource == a.resolve.index; });
            const auto it = std::find_if(q.desc.colors.begin(), q.desc.colors.end(), [&](const PassAttachment& c) { return c.texture.index == a.texture.index && c.mip == a.mip && c.layer == a.layer; });
            if (resolve_used || it == q.desc.colors.end() || it->resolve.valid() || it->store != rhi::StoreOp::Store || q.desc.queue != rhi::QueueType::Graphics) break;
            it->resolve = a.resolve;
            it->store = a.store;
            q.uses.push_back({a.resolve.index, Access::RenderTarget, rhi::TextureRange{0, 1, 0, 1}});
            p.folded = true;
            p.uses.clear();
            p.desc.colors.clear();
            p.desc.side_effects = false;
            break;
        }
    }
    // Culling: a pass survives with side effects, an exported write or a read by a surviving later pass.
    for (Impl::Pass& p : g.passes) p.culled = !p.desc.side_effects;
    for (Impl::Resource& r : g.resources) r.culled = true;
    std::vector<bool> needed(g.resources.size(), false);
    for (std::size_t r = 0; r < g.resources.size(); ++r) needed[r] = g.resources[r].exported;
    for (std::size_t k = g.passes.size(); k-- > 0;) {
        Impl::Pass& p = g.passes[k];
        bool keep = p.desc.side_effects;
        for (const Impl::Use& u : p.uses) if (is_write(u.access) && needed[u.resource]) keep = true;
        if (!keep) continue;
        p.culled = false;
        for (const Impl::Use& u : p.uses) { if (!is_write(u.access) || u.access == Access::RenderTarget || u.access == Access::DepthWrite) needed[u.resource] = true; }
        // a render target with LoadOp::Load depends on the previous content; one with Clear does not when it is all of its texture
        const auto single = [&](std::uint32_t ri) { const rhi::TextureDesc& d = g.resources[ri].tdesc; return std::max(1u, d.mips) == 1 && layers_of(d) == 1; };
        for (const PassAttachment& a : p.desc.colors) if (a.texture.valid() && a.load != rhi::LoadOp::Load && single(a.texture.index)) needed[a.texture.index] = false;
        if (p.desc.depth.texture.valid() && !p.desc.depth.read_only && p.desc.depth.load != rhi::LoadOp::Load && single(p.desc.depth.texture.index)) needed[p.desc.depth.texture.index] = false;
        for (const Impl::Use& u : p.uses) if (!is_write(u.access)) needed[u.resource] = true;
    }
    // lifetimes of the surviving passes
    for (Impl::Resource& r : g.resources) { r.first = 0xFFFFFFFFu; r.last = 0; }
    for (std::uint32_t i = 0; i < g.passes.size(); ++i) {
        if (g.passes[i].culled) continue;
        for (const Impl::Use& u : g.passes[i].uses) {
            Impl::Resource& r = g.resources[u.resource];
            r.culled = false;
            r.first = std::min(r.first, i);
            r.last = std::max(r.last, i);
        }
    }
    for (Impl::Resource& r : g.resources) if (r.exported && !r.transient) r.culled = false;
    // An attachment of one pass that is neither loaded nor stored nor read otherwise gets TextureUsage::Transient where the device has it
    std::vector<std::uint32_t> owner(g.resources.size(), 0xFFFFFFFFu);
    std::vector<bool> attachment_only(g.resources.size(), true);
    for (std::uint32_t i = 0; i < g.passes.size(); ++i) {
        const Impl::Pass& p = g.passes[i];
        if (p.culled) continue;
        for (const Impl::Use& u : p.uses) {
            bool attached = false;
            for (const PassAttachment& a : p.desc.colors) if (a.texture.valid() && a.texture.index == u.resource) attached = a.load != rhi::LoadOp::Load && a.store == rhi::StoreOp::DontCare;
            const PassDepth& d = p.desc.depth;
            if (d.texture.valid() && d.texture.index == u.resource) attached = !d.read_only && d.load != rhi::LoadOp::Load && d.store == rhi::StoreOp::DontCare;
            if (!attached || (owner[u.resource] != 0xFFFFFFFFu && owner[u.resource] != i)) attachment_only[u.resource] = false;
            owner[u.resource] = i;
        }
    }
    for (std::uint32_t ri = 0; ri < g.resources.size(); ++ri) {
        Impl::Resource& r = g.resources[ri];
        if (!r.texture || !r.transient || r.culled || r.exported || owner[ri] == 0xFFFFFFFFu || !attachment_only[ri]) continue;
        if ((r.tdesc.usage & ~(rhi::TextureUsage::RenderTarget | rhi::TextureUsage::DepthStencil)) != 0 || r.tdesc.type != rhi::TextureType::Texture2D || r.tdesc.mips != 1 || r.tdesc.layers != 1) continue;
        r.attachment_only = true;
        // only where the device has tile memory: elsewhere the flag would split the heap's physicals for nothing
        if (g.device.capabilities().transient_attachments) r.tdesc.usage |= rhi::TextureUsage::Transient;
    }
    // Transient aliasing: a physical resource is reused after the previous occupant's last use; descs must match.
    for (Impl::Physical& p : g.heap) { p.used = false; p.last_use = 0; }
    std::vector<std::uint32_t> order;
    for (std::uint32_t r = 0; r < g.resources.size(); ++r) if (g.resources[r].transient && !g.resources[r].culled) order.push_back(r);
    std::sort(order.begin(), order.end(), [&](std::uint32_t a, std::uint32_t b) {
        return g.resources[a].first != g.resources[b].first ? g.resources[a].first < g.resources[b].first : a < b;
    });
    std::uint32_t physical_count = 0;
    for (const std::uint32_t ri : order) {
        Impl::Resource& r = g.resources[ri];
        std::uint32_t chosen = 0xFFFFFFFFu;
        for (std::uint32_t pi = 0; pi < g.heap.size(); ++pi) {
            Impl::Physical& p = g.heap[pi];
            if (p.released || p.texture != r.texture) continue;
            if (r.texture ? !same_desc(p.tdesc, r.tdesc) : !same_desc(p.bdesc, r.bdesc)) continue;
            if (p.used && p.last_use >= r.first) continue;
            chosen = pi;
            break;
        }
        if (chosen == 0xFFFFFFFFu) {
            Impl::Physical p;
            p.texture = r.texture;
            p.tdesc = r.tdesc;
            p.bdesc = r.bdesc;
            p.name = r.name;
            if (r.texture) { p.tdesc.name = p.name; p.th = g.device.create_texture(p.tdesc); p.tdesc.name = {}; }
            else { p.bdesc.name = p.name; p.bh = g.device.create_buffer(p.bdesc); p.bdesc.name = {}; }
            p.state = rhi::ResourceState::Common;
            std::uint32_t slot = 0xFFFFFFFFu;
            for (std::uint32_t pi = 0; pi < g.heap.size() && slot == 0xFFFFFFFFu; ++pi) if (g.heap[pi].released) slot = pi;
            if (slot == 0xFFFFFFFFu) { g.heap.push_back(std::move(p)); slot = static_cast<std::uint32_t>(g.heap.size() - 1); }
            else g.heap[slot] = std::move(p);
            chosen = slot;
        }
        Impl::Physical& p = g.heap[chosen];
        if (!p.used) ++physical_count;
        p.used = true;
        p.last_use = r.last;
        r.physical = chosen;
        r.th = p.th;
        r.bh = p.bh;
        r.state = p.state;  // the physical resource's state at the end of the previous occupant
        r.sub = p.sub;
    }
    // Unused heap resources go back to the device after idle_limit frames (0 on explicit resize/LowMemory trim).
    for (Impl::Physical& p : g.heap) {
        if (p.released) continue;
        if (p.used) { p.idle = 0; continue; }
        if (++p.idle > g.idle_limit) g.give_back(p);
    }
    if (g.trim_left > 0 && --g.trim_left == 0) g.idle_limit = kHeapIdleFrames;
    // Barriers: states live per physical resource, an aliased occupant starts where the previous one ended.
    std::uint32_t barrier_count = 0;
    std::vector<States> pstate(g.heap.size());
    for (std::size_t k = 0; k < g.heap.size(); ++k) pstate[k] = States{g.heap[k].state, g.heap[k].sub};
    std::vector<bool> started(g.resources.size(), false);
    for (Impl::Resource& r : g.resources) r.last_user = 0xFFFFFFFFu;
    // Queues first: the last user of an exported resource records its export transition.
    for (Impl::Pass& p : g.passes) p.queue = p.desc.queue;
    for (std::uint32_t ri = 0; ri < g.resources.size(); ++ri) {
        const Impl::Resource& r = g.resources[ri];
        if (!r.exported || r.culled) continue;
        std::uint32_t last = 0xFFFFFFFFu;
        for (std::uint32_t i = 0; i < g.passes.size(); ++i) if (!g.passes[i].culled) for (const Impl::Use& u : g.passes[i].uses) if (u.resource == ri) last = i;
        if (last != 0xFFFFFFFFu && !queue_can_transition(g.passes[last].queue, r.export_state)) g.passes[last].queue = rhi::QueueType::Graphics;
    }
    // a texture used in parts ends whole after its last user, from states only the graphics queue may leave
    for (std::uint32_t ri = 0; ri < g.resources.size(); ++ri) {
        const Impl::Resource& r = g.resources[ri];
        if (!r.texture || r.culled || (r.transient && !r.exported)) continue;
        std::uint32_t last = 0xFFFFFFFFu;
        bool parts = false;
        for (std::uint32_t i = 0; i < g.passes.size(); ++i) {
            if (g.passes[i].culled) continue;
            for (const Impl::Use& u : g.passes[i].uses) {
                if (u.resource != ri) continue;
                last = i;
                const rhi::TextureRange c = clamp_range(r.tdesc, u.range);
                parts = parts || c.mip != 0 || c.layer != 0 || c.mips != std::max(1u, r.tdesc.mips) || c.layers != layers_of(r.tdesc);
            }
        }
        if (parts && last != 0xFFFFFFFFu) g.passes[last].queue = rhi::QueueType::Graphics;
    }
    auto track = [&](Impl::Resource& r) -> Impl::Resource& {
        const std::size_t ri = static_cast<std::size_t>(&r - g.resources.data());
        if (r.transient && r.physical != 0xFFFFFFFFu && !started[ri]) { r.state = pstate[r.physical].uniform; r.sub = pstate[r.physical].sub; }
        started[ri] = true;
        return r;
    };
    auto settle = [&](Impl::Resource& r) { if (r.transient && r.physical != 0xFFFFFFFFu) pstate[r.physical] = States{r.state, r.sub}; };
    // a texture's transition of `range`, on its states; the barriers go to `out`
    auto move_texture = [&](Impl::Resource& r, const rhi::TextureRange& range, rhi::ResourceState want, std::vector<rhi::TextureBarrier>& out) {
        States st{r.state, std::move(r.sub)};
        const std::uint32_t n = transition(st, r.tdesc, r.th, range, want, out);
        r.state = st.uniform;
        r.sub = std::move(st.sub);
        return n;
    };
    const auto use_key = [&](std::uint32_t ri) -> std::size_t {
        const Impl::Resource& r = g.resources[ri];
        return r.transient && r.physical != 0xFFFFFFFFu ? g.resources.size() + r.physical : ri;
    };
    std::vector<bool> copy_read(g.resources.size() + g.heap.size(), false);
    std::vector<bool> copy_wrote(g.resources.size() + g.heap.size(), false);
    std::vector<rhi::TextureBarrier> moves;
    for (std::uint32_t i = 0; i < g.passes.size(); ++i) {
        Impl::Pass& p = g.passes[i];
        p.tbarriers.clear();
        p.bbarriers.clear();
        p.post_tbarriers.clear();
        p.post_bbarriers.clear();
        p.hoisted_into.clear();
        p.changes.clear();
        if (p.culled) continue;
        // a copy pass that must run on the graphics queue moves before its states are chosen: there it names each copy state, never Common, which a copy would promote
        if (p.queue == rhi::QueueType::Copy) {
            std::uint32_t h = i;
            while (h > 0 && (g.passes[h - 1].culled || g.passes[h - 1].queue != rhi::QueueType::Graphics)) --h;
            for (std::size_t k = 0; k < p.uses.size() && p.queue == rhi::QueueType::Copy; ++k)
                for (std::size_t j = 0; j < k; ++j) if (p.uses[j].resource == p.uses[k].resource) { p.queue = rhi::QueueType::Graphics; break; }  // two parts of one resource
            // a copy pass sharing a resource with an earlier copy pass (with a write) moves to graphics so a wait and barrier order them
            for (const Impl::Use& u : p.uses) {
                if (p.queue != rhi::QueueType::Copy) break;
                const std::size_t k = use_key(u.resource);
                if (copy_wrote[k] || (is_write(u.access) && copy_read[k])) { p.queue = rhi::QueueType::Graphics; break; }
            }
            for (const Impl::Use& u : p.uses) {
                if (p.queue != rhi::QueueType::Copy) break;
                Impl::Resource& r = track(g.resources[u.resource]);
                bool leaves = false;
                if (r.texture) {
                    States st{r.state, r.sub};
                    moves.clear();
                    (void)transition(st, r.tdesc, r.th, u.range, rhi::ResourceState::Common, moves);
                    for (const rhi::TextureBarrier& b : moves) leaves = leaves || !queue_can_transition(rhi::QueueType::Copy, b.before);
                } else {
                    leaves = !queue_can_transition(rhi::QueueType::Copy, r.state);
                }
                if (leaves && !(h > 0 && (r.last_user == 0xFFFFFFFFu || h - 1 >= r.last_user))) { p.queue = rhi::QueueType::Graphics; break; }
            }
        }
        for (const Impl::Use& u : p.uses) {
            Impl::Resource& r = track(g.resources[u.resource]);
            const rhi::ResourceState want = p.queue == rhi::QueueType::Copy ? rhi::ResourceState::Common : state_of(u.access);
            r.last_state = want;
            moves.clear();
            if (r.texture) {
                if (move_texture(r, u.range, want, moves) == 0) { settle(r); r.last_user = i; continue; }
            } else {
                if (r.state == want && want != rhi::ResourceState::ShaderWrite) { r.last_user = i; continue; }  // UAV to UAV needs a barrier between passes
            }
            bool can = queue_can_transition(p.queue, want);
            if (r.texture) for (const rhi::TextureBarrier& b : moves) can = can && queue_can_transition(p.queue, b.before);
            else can = can && queue_can_transition(p.queue, r.state);
            if (!can) {
                // Hoist the transition to the latest earlier graphics pass after the resource's last user, or run this pass on the graphics queue.
                std::uint32_t h = i;
                while (h > 0 && (g.passes[h - 1].culled || g.passes[h - 1].queue != rhi::QueueType::Graphics)) --h;
                if (h > 0 && (r.last_user == 0xFFFFFFFFu || h - 1 >= r.last_user)) {
                    Impl::Pass& gp = g.passes[h - 1];
                    if (r.texture) gp.post_tbarriers.insert(gp.post_tbarriers.end(), moves.begin(), moves.end());
                    else gp.post_bbarriers.push_back(rhi::BufferBarrier{r.bh, r.state, want});
                    p.hoisted_into.push_back(h - 1);
                    gp.changes.push_back(u.resource);
                    barrier_count += r.texture ? static_cast<std::uint32_t>(moves.size()) : 1u;
                    if (!r.texture) r.state = want;
                    settle(r);
                    r.last_user = i;
                    continue;
                }
                p.queue = rhi::QueueType::Graphics;
            }
            if (r.texture) p.tbarriers.insert(p.tbarriers.end(), moves.begin(), moves.end());
            else p.bbarriers.push_back(rhi::BufferBarrier{r.bh, r.state, want});
            p.changes.push_back(u.resource);
            barrier_count += r.texture ? static_cast<std::uint32_t>(moves.size()) : 1u;
            if (!r.texture) r.state = want;
            settle(r);
            r.last_user = i;
        }
        if (p.queue == rhi::QueueType::Copy) {
            for (const Impl::Use& u : p.uses) {
                const std::size_t k = use_key(u.resource);
                if (is_write(u.access)) copy_wrote[k] = true; else copy_read[k] = true;
            }
        } else {
            for (const Impl::Use& u : p.uses) { const std::size_t k = use_key(u.resource); copy_read[k] = false; copy_wrote[k] = false; }
        }
    }
    // the final transitions of exported resources follow the last surviving pass that uses them
    // an imported texture that is not exported ends whole, in the state of its last use, so its owner keeps one state for it
    for (std::uint32_t ri = 0; ri < g.resources.size(); ++ri) {
        Impl::Resource& r = g.resources[ri];
        const bool mixed = r.texture && !r.sub.empty();
        if (r.culled || (!r.exported && !(mixed && !r.transient)) || (!mixed && r.state == r.export_state)) continue;
        std::uint32_t last = 0xFFFFFFFFu;
        for (std::uint32_t i = 0; i < g.passes.size(); ++i) if (!g.passes[i].culled) for (const Impl::Use& u : g.passes[i].uses) if (u.resource == ri) last = i;
        if (last == 0xFFFFFFFFu) continue;
        Impl::Pass& p = g.passes[last];
        const rhi::ResourceState final_state = r.exported ? r.export_state : r.last_state;
        if (r.texture) barrier_count += move_texture(r, {}, final_state, p.post_tbarriers);
        else { p.post_bbarriers.push_back(rhi::BufferBarrier{r.bh, r.state, r.export_state}); r.state = r.export_state; ++barrier_count; }
        p.changes.push_back(ri);
        settle(r);
    }
    for (std::size_t k = 0; k < g.heap.size(); ++k) { g.heap[k].state = pstate[k].uniform; g.heap[k].sub = std::move(pstate[k].sub); }
    // Batches: consecutive surviving passes on one queue; a batch waits for the latest batch it reads from.
    g.batches.clear();
    std::vector<std::uint32_t> last_writer_batch(g.resources.size(), 0xFFFFFFFFu);
    // per physical target (an imported resource's own id) and queue, the latest batch that used it: a write or transition on another queue waits for it
    std::vector<std::array<std::uint32_t, 3>> last_use_batch(g.resources.size() + g.heap.size(), std::array<std::uint32_t, 3>{{0xFFFFFFFFu, 0xFFFFFFFFu, 0xFFFFFFFFu}});
    std::uint64_t completed[3] = {};
    for (int q = 0; q < 3; ++q) completed[q] = g.device.completed_value(static_cast<rhi::QueueType>(q));
    for (std::uint32_t i = 0; i < g.passes.size(); ++i) {
        Impl::Pass& p = g.passes[i];
        if (p.culled) continue;
        if (g.batches.empty() || g.batches.back().queue != p.queue) { Impl::Batch b; b.queue = p.queue; g.batches.push_back(b); }
        Impl::Batch& b = g.batches.back();
        p.batch = static_cast<std::uint32_t>(g.batches.size() - 1);
        b.passes.push_back(i);
        for (const Impl::Use& u : p.uses) {
            const std::uint32_t wb = last_writer_batch[u.resource];
            if (wb != 0xFFFFFFFFu && wb != p.batch && g.batches[wb].queue != b.queue) { b.wait_value[static_cast<int>(g.batches[wb].queue)] = std::max(b.wait_value[static_cast<int>(g.batches[wb].queue)], static_cast<std::uint64_t>(wb) + 1); b.waits = true; }
        }
        for (const std::uint32_t h : p.hoisted_into) {
            const std::uint32_t hb = g.passes[h].batch;
            if (hb != p.batch && g.batches[hb].queue != b.queue) { b.wait_value[static_cast<int>(g.batches[hb].queue)] = std::max(b.wait_value[static_cast<int>(g.batches[hb].queue)], static_cast<std::uint64_t>(hb) + 1); b.waits = true; }
        }
        const auto after_users = [&](std::uint32_t ri) {
            for (int q = 0; q < 3; ++q) {
                const std::uint32_t ub = last_use_batch[use_key(ri)][static_cast<std::size_t>(q)];
                if (ub == 0xFFFFFFFFu || ub == p.batch || static_cast<rhi::QueueType>(q) == b.queue) continue;
                b.wait_value[q] = std::max(b.wait_value[q], static_cast<std::uint64_t>(ub) + 1);
                b.waits = true;
            }
        };
        // A completed copy may still owe the texture an ownership acquire.
        const auto after_frames = [&](std::uint32_t ri) {
            const Impl::Resource& r = g.resources[ri];
            if (!r.transient || r.physical == 0xFFFFFFFFu) return;
            const Impl::Physical& ph = g.heap[r.physical];
            for (int q = 0; q < 3; ++q) {
                const std::uint64_t v = ph.use_value[q];
                const bool handover = r.texture && static_cast<rhi::QueueType>(q) == rhi::QueueType::Copy;
                if (v == 0 || static_cast<rhi::QueueType>(q) == b.queue || (!handover && completed[q] >= v)) continue;
                b.prior_value[q] = std::max(b.prior_value[q], v);
                b.waits = true;
            }
        };
        for (const Impl::Use& u : p.uses) if (is_write(u.access)) { after_users(u.resource); after_frames(u.resource); }
        for (const std::uint32_t ri : p.changes) { after_users(ri); after_frames(ri); }
        for (const Impl::Use& u : p.uses) if (is_write(u.access)) last_writer_batch[u.resource] = p.batch;
        for (const Impl::Use& u : p.uses) last_use_batch[use_key(u.resource)][static_cast<std::size_t>(b.queue)] = p.batch;
    }
    for (Impl::StateNote& n : g.state_notes) if (n.on_write && last_writer_batch[n.resource] == Impl::kNoPass) n.on_write = {};
    // Recording DAG: order only passes in a batch that share a physical slot with a mutating access; disjoint chains stay parallel.
    auto physical_key = [&](std::uint32_t ri) -> Impl::PhysicalKey {
        const Impl::Resource& r = g.resources[ri];
        if (r.texture) {
            if (r.th.valid()) return Impl::PhysicalKey{true, r.th.index, r.th.generation};
            return Impl::PhysicalKey{true, r.transient && r.physical != 0xFFFFFFFFu ? r.physical : (0x80000000u | ri), 0};
        }
        if (r.bh.valid()) return Impl::PhysicalKey{false, r.bh.index, r.bh.generation};
        return Impl::PhysicalKey{false, r.transient && r.physical != 0xFFFFFFFFu ? r.physical : (0x80000000u | ri), 0};
    };
    auto touch_physical = [&](const Impl::PhysicalKey& k, bool mutates) {
        for (Impl::TouchedPhysical& t : g.dag_touched_scratch) {
            if (t.key == k) { t.mutates = t.mutates || mutates; return; }
        }
        g.dag_touched_scratch.push_back(Impl::TouchedPhysical{k, mutates});
    };
    auto find_dag_state = [&](const Impl::PhysicalKey& k) -> Impl::PhysicalState* {
        for (Impl::PhysicalState& st : g.dag_state_scratch) if (st.key == k) return &st;
        return nullptr;
    };
    for (Impl::Batch& b : g.batches) {
        const std::uint32_t n = static_cast<std::uint32_t>(b.passes.size());
        b.in_degree.assign(n, 0);
        b.roots.clear();
        b.succ_offset.clear();
        b.succ_list.clear();
        g.dag_state_scratch.clear();
        g.dag_readers_scratch.clear();
        g.dag_edges_scratch.clear();
        for (std::uint32_t li = 0; li < n; ++li) {
            const std::uint32_t pi = b.passes[li];
            const Impl::Pass& p = g.passes[pi];
            g.dag_touched_scratch.clear();
            for (const Impl::Use& u : p.uses) touch_physical(physical_key(u.resource), is_write(u.access));
            for (const rhi::TextureBarrier& tb : p.tbarriers) if (tb.texture.valid()) touch_physical(Impl::PhysicalKey{true, tb.texture.index, tb.texture.generation}, true);
            for (const rhi::TextureBarrier& tb : p.post_tbarriers) if (tb.texture.valid()) touch_physical(Impl::PhysicalKey{true, tb.texture.index, tb.texture.generation}, true);
            for (const rhi::BufferBarrier& bb : p.bbarriers) if (bb.buffer.valid() && (is_write_state(bb.before) || is_write_state(bb.after))) touch_physical(Impl::PhysicalKey{false, bb.buffer.index, bb.buffer.generation}, true);
            for (const rhi::BufferBarrier& bb : p.post_bbarriers) if (bb.buffer.valid() && (is_write_state(bb.before) || is_write_state(bb.after))) touch_physical(Impl::PhysicalKey{false, bb.buffer.index, bb.buffer.generation}, true);
            g.dag_preds_scratch.clear();
            auto add_pred = [&](std::uint32_t pred) {
                if (pred == Impl::kNoPass || pred == li) return;
                for (const std::uint32_t prev : g.dag_preds_scratch) if (prev == pred) return;
                g.dag_preds_scratch.push_back(pred);
            };
            for (const Impl::TouchedPhysical& t : g.dag_touched_scratch) {
                if (const Impl::PhysicalState* st = find_dag_state(t.key)) {
                    if (t.mutates) {
                        if (st->readers_head != Impl::kNoPass) {
                            for (std::uint32_t rn = st->readers_head; rn != Impl::kNoPass; rn = g.dag_readers_scratch[rn].next)
                                add_pred(g.dag_readers_scratch[rn].local_pass);
                        } else {
                            add_pred(st->last_writer);
                        }
                    } else {
                        add_pred(st->last_writer);
                    }
                }
            }
            std::uint32_t depth = 0;
            for (const std::uint32_t pred : g.dag_preds_scratch) {
                depth = std::max(depth, g.passes[b.passes[pred]].wave + 1);
                g.dag_edges_scratch.push_back(Impl::DagEdge{pred, li});
            }
            g.passes[pi].wave = depth;
            b.in_degree[li] = static_cast<std::uint32_t>(g.dag_preds_scratch.size());
            if (b.in_degree[li] == 0) b.roots.push_back(li);
            for (const Impl::TouchedPhysical& t : g.dag_touched_scratch) {
                Impl::PhysicalState* st = find_dag_state(t.key);
                if (st == nullptr) {
                    g.dag_state_scratch.push_back(Impl::PhysicalState{t.key, Impl::kNoPass, Impl::kNoPass});
                    st = &g.dag_state_scratch.back();
                }
                if (t.mutates) {
                    st->last_writer = li;
                    st->readers_head = Impl::kNoPass;
                } else {
                    const std::uint32_t idx = static_cast<std::uint32_t>(g.dag_readers_scratch.size());
                    g.dag_readers_scratch.push_back(Impl::ReaderNode{li, st->readers_head});
                    st->readers_head = idx;
                }
            }
        }
        g.dag_out_scratch.assign(n, 0);
        for (const Impl::DagEdge& e : g.dag_edges_scratch) ++g.dag_out_scratch[e.from];
        b.succ_offset.resize(static_cast<std::size_t>(n) + 1);
        b.succ_offset[0] = 0;
        for (std::uint32_t li = 0; li < n; ++li) b.succ_offset[li + 1] = b.succ_offset[li] + g.dag_out_scratch[li];
        b.succ_list.resize(g.dag_edges_scratch.size());
        std::copy(b.succ_offset.begin(), b.succ_offset.begin() + static_cast<std::ptrdiff_t>(n), g.dag_out_scratch.begin());
        for (const Impl::DagEdge& e : g.dag_edges_scratch) b.succ_list[g.dag_out_scratch[e.from]++] = e.to;
        // deepest chain first: the caller runs roots[0] and a pass continues into its first ready successor
        std::vector<std::uint32_t>& height = g.dag_height_scratch;
        height.assign(n, 1);
        for (std::uint32_t li = n; li-- > 0;)
            for (std::uint32_t e = b.succ_offset[li]; e < b.succ_offset[li + 1]; ++e) height[li] = std::max(height[li], height[b.succ_list[e]] + 1);
        const auto sort_deeper = [&height](std::vector<std::uint32_t>::iterator first, std::vector<std::uint32_t>::iterator last) {
            if (last - first >= 2) std::stable_sort(first, last, [&height](std::uint32_t x, std::uint32_t y) { return height[x] > height[y]; });
        };
        sort_deeper(b.roots.begin(), b.roots.end());
        for (std::uint32_t li = 0; li < n; ++li) sort_deeper(b.succ_list.begin() + static_cast<std::ptrdiff_t>(b.succ_offset[li]), b.succ_list.begin() + static_cast<std::ptrdiff_t>(b.succ_offset[li + 1]));
    }
    // timestamps: two per pass, while someone reads them (GpuTiming); a pool made for passes that nobody times any more goes
    const bool timed = g.device.capabilities().timestamps && (timing_ == GpuTiming::On || (timing_ == GpuTiming::Auto && core::profiler_consumers() != 0));
    g.timing = timed;
    const std::uint32_t needed_ts = static_cast<std::uint32_t>(g.passes.size()) * 2;
    if (!timed && !g.timestamps.empty()) {
        for (rhi::QueryPoolHandle& t : g.timestamps) if (t.valid()) g.device.destroy(t);
        g.timestamps.clear();
        g.timestamp_capacity = 0;
        g.last_timed.clear();
        g.slot_names.clear();
        g.slot_frame.clear();
        g.slot_device_frame.clear();
        g.slot_submit.clear();
    }
    if (timed && needed_ts > g.timestamp_capacity) {
        for (rhi::QueryPoolHandle& t : g.timestamps) if (t.valid()) g.device.destroy(t);
        g.timestamps.clear();
        for (std::uint32_t i = 0; i < std::max(1u, g.device.frames_in_flight()); ++i) g.timestamps.push_back(g.device.create_query_pool(needed_ts));
        g.timestamp_capacity = needed_ts;
        g.timing_epoch = g.frame;
        g.last_timed.clear();
        g.slot_names.clear();
        g.slot_frame.clear();
        g.slot_device_frame.clear();
        g.slot_submit.clear();
    }
    // the frame timer: the device's span where it has one, else a timestamp pair unless every pass is timed already
    const std::size_t in_flight = std::max(1u, g.device.frames_in_flight());
    const std::size_t history = !frame_timer_ ? 0 : g.device.capabilities().frame_gpu_span ? rhi::FrameRuns::kReadable : in_flight;
    if (g.frame_slots.size() != history) {
        g.frame_slots.assign(history, Impl::FrameSlot{});
        g.next_time = g.frame;
    }
    const bool pair = frame_timer_ && !timed && !g.device.capabilities().frame_gpu_span && g.device.capabilities().timestamps;
    if (!pair && !g.frame_pools.empty()) {
        for (rhi::QueryPoolHandle& t : g.frame_pools) if (t.valid()) g.device.destroy(t);
        g.frame_pools.clear();
    }
    if (pair && g.frame_pools.empty()) {
        for (std::size_t i = 0; i < in_flight; ++i) g.frame_pools.push_back(g.device.create_query_pool(2));
        g.frame_epoch = g.frame;
    }
    // frame debugger data
    data_ = FrameData{};
    data_.frame = g.frame;
    std::uint32_t culled_count = 0, transient_count = 0, folded_count = 0;
    for (std::uint32_t i = 0; i < g.passes.size(); ++i) {
        const Impl::Pass& p = g.passes[i];
        data_.passes.push_back(PassStats{p.name, p.queue, p.culled, p.batch, p.wave, 0, static_cast<std::uint32_t>(p.tbarriers.size() + p.bbarriers.size() + p.post_tbarriers.size() + p.post_bbarriers.size())});
        if (p.culled) ++culled_count;
        if (p.folded) ++folded_count;
    }
    for (const Impl::Resource& r : g.resources) {
        data_.resources.push_back(ResourceStats{r.name, r.transient, r.texture, r.physical, r.first, r.last, r.culled, r.attachment_only});
        if (r.transient && !r.culled) ++transient_count;
    }
    for (const Impl::Batch& b : g.batches) data_.batches.push_back(BatchStats{b.queue, b.passes.front(), static_cast<std::uint32_t>(b.passes.size()), b.waits});
    data_.transient_count = transient_count;
    data_.physical_count = physical_count;
    data_.barrier_count = barrier_count;
    data_.culled_count = culled_count;
    data_.folded_count = folded_count;
    std::vector<bool> dropped(g.resources.size(), false);
    for (const Impl::Pass& p : g.passes) {
        if (p.culled) continue;
        const auto attach = [&](std::uint32_t resource, rhi::LoadOp load, rhi::StoreOp store) {
            if (load == rhi::LoadOp::Load && dropped[resource]) ++data_.dropped_loads;
            dropped[resource] = store == rhi::StoreOp::DontCare;
        };
        for (const PassAttachment& a : p.desc.colors) if (a.texture.valid()) attach(a.texture.index, a.load, a.store);
        if (p.desc.depth.texture.valid()) attach(p.desc.depth.texture.index, p.desc.depth.load, p.desc.depth.store);
    }
    g.compiled = true;
    g.declaring = false;
    return true;
}

rhi::TextureHandle PassContext::texture(TextureId id) const noexcept { return graph.physical_texture(id); }
rhi::BufferHandle PassContext::buffer(BufferId id) const noexcept { return graph.physical_buffer(id); }
rhi::TextureDesc Graph::texture_desc(TextureId id) const noexcept { return id.valid() && id.index < impl_->resources.size() && impl_->resources[id.index].texture ? impl_->resources[id.index].tdesc : rhi::TextureDesc{}; }
rhi::TextureHandle Graph::physical_texture(TextureId id) const noexcept { return id.valid() && id.index < impl_->resources.size() ? impl_->resources[id.index].th : rhi::TextureHandle{}; }
rhi::BufferHandle Graph::physical_buffer(BufferId id) const noexcept { return id.valid() && id.index < impl_->resources.size() ? impl_->resources[id.index].bh : rhi::BufferHandle{}; }
rhi::ResourceState Graph::final_state(ResourceId id) const noexcept { return id.valid() && id.index < impl_->resources.size() ? impl_->resources[id.index].state : rhi::ResourceState::Common; }

namespace {
// A stamp a second or more before the newest one seen: the device's clock began anew.
bool clock_restarted(std::uint64_t end, std::uint64_t seen) noexcept { return end + 1'000'000'000 <= seen; }
// A frame's time from its first and last stamp, without what the frame before still ran in, at least 1 ns as 0 means no reading.
std::uint64_t own_time(std::uint64_t begin, std::uint64_t end, std::uint64_t& seen) noexcept {
    if (clock_restarted(end, seen)) seen = 0;
    const std::uint64_t from = std::max(begin, seen);
    seen = std::max(seen, end);
    return end > from ? end - from : 1;
}
}  // namespace

std::vector<FrameTime> Graph::drain_frame_times() {
    Impl& g = *impl_;
    std::vector<FrameTime> times;
    if (g.frame_slots.empty()) return times;
    if (g.device.capabilities().frame_gpu_span) {
        FrameTime time{};
        while (g.read_span(time, true)) times.push_back(time);
    } else {
        for (; g.next_time < g.frame; ++g.next_time) {
            const std::size_t i = g.next_time % g.frame_slots.size();
            Impl::FrameSlot& slot = g.frame_slots[i];
            if (!slot.recorded) continue;
            slot.recorded = false;
            const bool pair = !g.frame_pools.empty();
            if (pair ? g.next_time < g.frame_epoch : g.timestamps.empty() || g.next_time < g.timing_epoch) continue;
            const auto pool = pair ? g.frame_pools[i] : g.timestamps[i];
            std::vector<std::uint64_t> ns(pair ? 2u : g.timestamp_capacity);
            const auto first = pair ? 0u : 2u * slot.first, last = pair ? 1u : 2u * slot.last + 1;
            if (pool.valid() && last < ns.size() && g.device.resolve_timestamps(pool, ns) && ns[first] != 0 && ns[last] >= ns[first])
                times.push_back({g.next_time, own_time(ns[first], ns[last], g.timer_end)});
        }
    }
    for (const auto& t : times) core::counter("gpu-frame-span-ns", "rendergraph", static_cast<std::int64_t>(t.ns));
    return times;
}

void Graph::execute() {
    JAGE_PROFILE_ZONE("execute", "rendergraph");
    Impl& g = *impl_;
    if (!g.compiled) { core::emit(core::Severity::Error, "rendergraph", "execute before compile"); return; }
    // This slot's pool finished frames_in_flight frames ago: its times are this frame's debugger data.
    const rhi::QueryPoolHandle pool = !g.timing || g.timestamps.empty() ? rhi::QueryPoolHandle{} : g.timestamps[static_cast<std::size_t>(g.frame % g.timestamps.size())];
    const std::size_t frame_slot = g.frame_slots.empty() ? 0 : static_cast<std::size_t>(g.frame % g.frame_slots.size());
    const rhi::QueryPoolHandle frame_pool = g.frame_pools.empty() ? rhi::QueryPoolHandle{} : g.frame_pools[static_cast<std::size_t>(g.frame % g.frame_pools.size())];
    // the frame timer's record of the frame that wrote this slot, read before this frame writes it
    const Impl::FrameSlot timed_slot = g.frame_slots.empty() ? Impl::FrameSlot{} : g.frame_slots[frame_slot];
    bool span_from_passes = false;
    const bool spans = g.device.capabilities().frame_gpu_span;
    if (g.frame_slots.empty()) {
        g.next_time = g.frame + 1;
    } else if (spans) {
        FrameTime time{};
        if (g.read_span(time, false)) {
            data_.gpu_frame = time.frame;
            data_.gpu_frame_ns = time.ns;
        }
        if (g.frame - g.next_time == g.frame_slots.size()) ++g.next_time;
    } else if (g.frame - g.next_time >= g.frame_slots.size()) {
        data_.gpu_frame = g.next_time++;
        if (timed_slot.recorded && frame_pool.valid() && g.frame >= g.frame_epoch + g.frame_pools.size()) {
            std::uint64_t pair_ns[2] = {0, 0};
            if (g.device.resolve_timestamps(frame_pool, pair_ns) && pair_ns[0] != 0 && pair_ns[1] >= pair_ns[0]) data_.gpu_frame_ns = own_time(pair_ns[0], pair_ns[1], g.timer_end);
        } else {
            span_from_passes = timed_slot.recorded;
        }
    }
    data_.gpu_pending_from = g.next_time;
    // the first and last graphics pass this frame records: the frame timer's ends
    std::uint32_t first_graphics = 0xFFFFFFFFu, last_graphics = 0;
    for (const Impl::Batch& b : g.batches) {
        if (b.queue == rhi::QueueType::Copy) continue;
        for (const std::uint32_t pi : b.passes) { first_graphics = std::min(first_graphics, pi); last_graphics = std::max(last_graphics, pi); }
    }
    if (!g.frame_slots.empty()) g.frame_slots[frame_slot] = Impl::FrameSlot{g.device.frame_index(), first_graphics, last_graphics, spans ? !g.batches.empty() : first_graphics != 0xFFFFFFFFu};
    if (pool.valid() && g.frame >= g.timing_epoch + g.timestamps.size()) {
        std::vector<std::uint64_t> ns(g.timestamp_capacity);
        const std::size_t slot = static_cast<std::size_t>(g.frame % g.timestamps.size());
        if (slot < g.slot_names.size() && g.device.resolve_timestamps(pool, ns)) {
            // the frame timer's span from the same resolve when passes are timed and neither the device nor a pair gives it
            if (span_from_passes && 2u * timed_slot.last + 1u < ns.size() && ns[2u * timed_slot.first] != 0 && ns[2u * timed_slot.last + 1u] >= ns[2u * timed_slot.first])
                data_.gpu_frame_ns = own_time(ns[2u * timed_slot.first], ns[2u * timed_slot.last + 1u], g.timer_end);
            // the times belong to the passes of the frame that wrote this pool, which may have had other passes than this one
            const std::vector<std::string>& names = g.slot_names[slot];
            g.last_timed.clear();
            std::uint64_t gpu = 0, first = ~std::uint64_t{0}, last = 0;
            for (std::size_t i = 0; i < names.size() && 2 * i + 1 < ns.size(); ++i) {
                if (names[i].empty() || ns[2 * i + 1] <= ns[2 * i]) continue;
                first = std::min(first, ns[2 * i]);
                last = std::max(last, ns[2 * i + 1]);
            }
            // what ran before this frame was done: the device's runs of the frames before, else all up to the last pass of the frame before
            std::vector<rhi::GpuRun> before, mine;
            if (g.device.capabilities().frame_gpu_span) {
                (void)g.device.earlier_gpu_runs(g.slot_device_frame[slot], before);
            } else if (last != 0) {
                if (clock_restarted(last, g.passes_end)) g.passes_end = 0;
                if (g.passes_end != 0) before.push_back(rhi::GpuRun{0, static_cast<std::int64_t>(g.passes_end)});
                g.passes_end = std::max(g.passes_end, last);
            }
            for (std::size_t i = 0; i < names.size() && 2 * i + 1 < ns.size(); ++i) {
                if (names[i].empty()) continue;
                const bool ran = ns[2 * i + 1] > ns[2 * i];
                const std::uint64_t t = ran ? ns[2 * i + 1] - ns[2 * i] : 0;
                const rhi::GpuRun own[] = {{static_cast<std::int64_t>(ns[2 * i]), static_cast<std::int64_t>(ns[2 * i + 1])}};
                g.last_timed.push_back(PassTime{names[i], t, ran ? ns[2 * i] - first : 0, ran ? rhi::shared_ns(own, before) : 0});
                if (ran) mine.push_back(own[0]);
                if (ran && g.slot_submit[slot] > 0 && ns[2*i+1] - first < 86'400'000'000'000ull) {
                    const auto begin = g.slot_submit[slot] + static_cast<core::Nanoseconds>(ns[2*i] - first);
                    core::profile_point(core::TraceKind::Gpu, names[i], "GPU", static_cast<std::int64_t>(g.slot_frame[slot]),
                                        begin, begin + static_cast<core::Nanoseconds>(t));
                }
                gpu += t;
            }
            g.last_timed_frame = g.slot_frame[slot];
            rhi::merge_runs(mine);
            g.last_own_ns = rhi::runs_ns(mine) - rhi::shared_ns(mine, before);
            core::counter("gpu-frame-ns", "rendergraph", static_cast<std::int64_t>(gpu));  // the passes' GPU time, frames_in_flight frames ago
        }
    }
    if (data_.gpu_frame_ns != 0) core::counter("gpu-frame-span-ns", "rendergraph", static_cast<std::int64_t>(data_.gpu_frame_ns));
    if (pool.valid()) {
        const std::size_t slot = static_cast<std::size_t>(g.frame % g.timestamps.size());
        if (g.slot_names.size() < g.timestamps.size()) { g.slot_names.resize(g.timestamps.size()); g.slot_frame.resize(g.timestamps.size(), 0); g.slot_device_frame.resize(g.timestamps.size(), 0); g.slot_submit.resize(g.timestamps.size()); }
        g.slot_names[slot].clear();
        for (const Impl::Pass& p : g.passes) g.slot_names[slot].push_back(p.culled ? std::string() : p.name);  // a culled pass writes no timestamp
        g.slot_frame[slot] = g.frame;
        g.slot_device_frame[slot] = g.device.frame_index();
    }
    data_.timed = g.last_timed;
    data_.timed_frame = g.last_timed_frame;
    data_.gpu_own_ns = g.last_timed.empty() ? 0 : g.last_own_ns;
    // each pass takes the time of the timed frame's pass of the same name and occurrence
    std::map<std::string, std::uint32_t> seen;
    if (!g.last_timed.empty()) for (PassStats& ps : data_.passes) {
        const std::uint32_t nth = seen[ps.name]++;
        std::uint32_t k = 0;
        for (const PassTime& t : g.last_timed) if (t.name == ps.name && k++ == nth) { ps.gpu_ns = t.gpu_ns; ps.beside_ns = t.beside_ns; break; }
    }
    std::vector<std::uint64_t> batch_values(g.batches.size(), 0);
    bool external_done[3] = {};
    for (auto& row : g.external_encoded) for (std::uint64_t& v : row) v = 0;
    for (std::uint32_t bi = 0; bi < g.batches.size(); ++bi) {
        Impl::Batch& b = g.batches[bi];
        for (const std::uint32_t pi : b.passes) {
            g.passes[pi].list = g.list_for(b.queue, g.passes[pi].name);
            if (g.passes[pi].list == nullptr) { core::emit(core::Severity::Error, "rendergraph", "execute: the device could not create a command list"); return; }
        }
        auto record_pass = [&](std::uint32_t pi) {
            Impl::Pass& p = g.passes[pi];
            rhi::CommandList& cl = *p.list;
            // every pass's pair while passes are timed, else the frame timer's pair on the first and last graphics pass
            struct Stamps { rhi::QueryPoolHandle pool; std::uint32_t begin = rhi::kNoTimestamp, end = rhi::kNoTimestamp; } stamps;
            if (pool.valid()) stamps = Stamps{pool, pi * 2, pi * 2 + 1};
            else if (frame_pool.valid() && (pi == first_graphics || pi == last_graphics)) stamps = Stamps{frame_pool, pi == first_graphics ? 0u : rhi::kNoTimestamp, pi == last_graphics ? 1u : rhi::kNoTimestamp};
            cl.begin();
            cl.push_marker(p.name);
            if (!p.tbarriers.empty() || !p.bbarriers.empty()) cl.barrier(p.tbarriers, p.bbarriers);
            {
                // every declared read, also those without a state change (bindless reads need it on Metal)
                std::vector<rhi::TextureHandle> rt;
                std::vector<rhi::BufferHandle> rb;
                for (const Impl::Use& u : p.uses) {
                    if (u.access != Access::ShaderRead && u.access != Access::DepthRead && u.access != Access::IndirectArgument) continue;
                    const Impl::Resource& r = g.resources[u.resource];
                    if (r.texture) rt.push_back(r.th); else rb.push_back(r.bh);
                }
                if (!rt.empty() || !rb.empty()) cl.use_resources(rt, rb);
            }
            const bool has_targets = !p.desc.colors.empty() || p.desc.depth.texture.valid();
            const bool compute_pass = !has_targets && p.desc.queue != rhi::QueueType::Copy && p.desc.execute && !opens_own_pass(p.desc) && !copies_only(p.desc);
            // a pass that opens no pass here is timed around all it records
            const bool bare = !has_targets && !compute_pass;
            if (bare && stamps.pool.valid() && stamps.begin != rhi::kNoTimestamp) cl.write_timestamp(stamps.pool, stamps.begin);
            if (p.desc.prologue) { PassContext pre{*this, g.device, cl, pi}; p.desc.prologue(pre); }
            if (has_targets) {
                rhi::RenderPassDesc rp;
                rp.name = p.name;
                rp.color_count = static_cast<std::uint32_t>(std::min<std::size_t>(p.desc.colors.size(), rhi::kMaxColorTargets));
                for (std::uint32_t i = 0; i < rp.color_count; ++i) {
                    const PassAttachment& a = p.desc.colors[i];
                    rp.colors[i].texture = g.resources[a.texture.index].th;
                    if (a.resolve.valid()) rp.colors[i].resolve = g.resources[a.resolve.index].th;
                    rp.colors[i].load = a.load;
                    rp.colors[i].store = a.store;
                    rp.colors[i].mip = a.mip;
                    rp.colors[i].layer = a.layer;
                    std::memcpy(rp.colors[i].clear, a.clear, sizeof a.clear);
                }
                if (p.desc.depth.texture.valid()) {
                    rp.depth.texture = g.resources[p.desc.depth.texture.index].th;
                    rp.depth.load = p.desc.depth.load;
                    rp.depth.store = p.desc.depth.store;
                    rp.depth.clear_depth = p.desc.depth.clear_depth;
                    rp.depth.resolve_mode = p.desc.depth.resolve_mode;
                    if (p.desc.depth.resolve.valid()) rp.depth.resolve = g.resources[p.desc.depth.resolve.index].th;
                }
                if (stamps.pool.valid()) { rp.timestamps = stamps.pool; rp.timestamp_begin = stamps.begin; rp.timestamp_end = stamps.end; }
                cl.begin_render_pass(rp);
                PassContext ctx{*this, g.device, cl, pi};
                if (p.desc.execute) p.desc.execute(ctx);
                cl.end_render_pass();
            } else if (compute_pass) {
                rhi::ComputePassDesc cp;
                cp.name = p.name;
                if (stamps.pool.valid()) { cp.timestamps = stamps.pool; cp.timestamp_begin = stamps.begin; cp.timestamp_end = stamps.end; }
                cl.begin_compute_pass(cp);
                PassContext ctx{*this, g.device, cl, pi};
                p.desc.execute(ctx);
                cl.end_compute_pass();
            } else if (p.desc.execute) {
                PassContext ctx{*this, g.device, cl, pi};
                p.desc.execute(ctx);
            }
            if (p.desc.epilogue) { PassContext post{*this, g.device, cl, pi}; p.desc.epilogue(post); }
            if (bare && stamps.pool.valid() && stamps.end != rhi::kNoTimestamp) cl.write_timestamp(stamps.pool, stamps.end);
            if (!p.post_tbarriers.empty() || !p.post_bbarriers.empty()) cl.barrier(p.post_tbarriers, p.post_bbarriers);
            cl.pop_marker();
            cl.end();
        };
        std::vector<GraphicsReceipt> receipts;
        rhi::CommandList* prefix = nullptr;
        jobs::Counter prefix_done;
        if (b.queue == rhi::QueueType::Graphics && !g.prefixes.empty()) {
            prefix = g.list_for(b.queue, "graphics-prefix");
            if (prefix) {
                auto record_prefix = [&] {
                    prefix->begin();
                    for (auto& record : g.prefixes) {
                        if (auto receipt = record(*prefix)) receipts.push_back(std::move(receipt));
                    }
                    prefix->end();
                };
                if (jobs::started()) jobs::run(jobs::JobDesc{"graphics-prefix", "rendergraph", record_prefix, &prefix_done});
                else record_prefix();
            }
        }
        if (!jobs::started() || b.passes.size() <= 1) {
            for (const std::uint32_t pi : b.passes) record_pass(pi);
        } else if (b.succ_list.empty()) {
            jobs::Counter c;
            jobs::parallel_for(jobs::ParallelForDesc{"record", "rendergraph", b.passes.size(), 1, [&](std::size_t begin, std::size_t end) {
                for (std::size_t k = begin; k < end; ++k) record_pass(b.passes[k]);
            }, &c});
            jobs::wait(c);
        } else {
            constexpr std::size_t kInlineRem = 64;
            std::atomic<std::uint32_t> stack_rem[kInlineRem];
            std::unique_ptr<std::atomic<std::uint32_t>[]> heap_rem;
            std::atomic<std::uint32_t>* rem = stack_rem;
            if (b.passes.size() > kInlineRem) {
                heap_rem = std::make_unique<std::atomic<std::uint32_t>[]>(b.passes.size());
                rem = heap_rem.get();
            }
            for (std::size_t li = 0; li < b.passes.size(); ++li) rem[li].store(b.in_degree[li], std::memory_order_relaxed);
            jobs::Counter done;
            struct DagRunner {
                const Impl::Batch& batch;
                std::atomic<std::uint32_t>* rem;
                jobs::Counter& done;
                decltype(record_pass)& record;
                void run(std::uint32_t li) const {
                    for (;;) {
                        record(batch.passes[li]);
                        std::uint32_t next_inline = Impl::kNoPass;
                        for (std::uint32_t e = batch.succ_offset[li]; e < batch.succ_offset[li + 1]; ++e) {
                            const std::uint32_t sj = batch.succ_list[e];
                            if (rem[sj].fetch_sub(1, std::memory_order_acq_rel) == 1) {
                                if (next_inline == Impl::kNoPass) next_inline = sj;
                                else jobs::run(jobs::JobDesc{"record", "rendergraph", [this, sj] { run(sj); }, &done});
                            }
                        }
                        if (next_inline == Impl::kNoPass) break;
                        li = next_inline;
                    }
                }
            };
            const DagRunner runner{b, rem, done, record_pass};
            for (std::size_t r = 1; r < b.roots.size(); ++r) {
                const std::uint32_t root = b.roots[r];
                jobs::run(jobs::JobDesc{"record", "rendergraph", [&runner, root] { runner.run(root); }, &done});
            }
            if (!b.roots.empty()) runner.run(b.roots[0]);
            jobs::wait(done);
        }
        if (b.queue == rhi::QueueType::Graphics && !g.prefixes.empty()) {
            if (prefix && jobs::started()) jobs::wait(prefix_done);
            g.prefixes.clear();
        }
        for (int q = 0; q < 3; ++q) if (b.wait_value[q] != 0 && static_cast<rhi::QueueType>(q) != b.queue) g.device.queue_wait(b.queue, static_cast<rhi::QueueType>(q), batch_values[static_cast<std::size_t>(b.wait_value[q] - 1)]);
        // a wait of this frame on that queue is for a higher value of its fence and covers the earlier frame's
        for (int q = 0; q < 3; ++q) if (b.prior_value[q] != 0 && b.wait_value[q] == 0 && static_cast<rhi::QueueType>(q) != b.queue) g.device.queue_wait(b.queue, static_cast<rhi::QueueType>(q), b.prior_value[q]);
        // also a wait on the batch's own queue: Metal starts a command buffer before an earlier one of its queue ends unless an event orders them (a staged texture copy)
        if (!external_done[static_cast<int>(b.queue)]) {
            external_done[static_cast<int>(b.queue)] = true;
            for (int q = 0; q < 3; ++q) {
                if (g.external_wait[q] == 0) continue;
                g.device.queue_wait(b.queue, static_cast<rhi::QueueType>(q), g.external_wait[q]);
                g.external_encoded[static_cast<int>(b.queue)][q] = g.external_wait[q];
            }
        }
        std::vector<rhi::CommandList*> lists;
        if (prefix) lists.push_back(prefix);
        for (const std::uint32_t pi : b.passes) lists.push_back(g.passes[pi].list);
        const auto refused = receipts.empty() ? 0 : g.device.refused_submits();
        if (bi == 0 && pool.valid())
            g.slot_submit[static_cast<std::size_t>(g.frame % g.timestamps.size())] = core::profile_stream_active() ? core::now() : 0;
        const std::uint64_t v = g.device.submit(b.queue, lists);
        if (!receipts.empty()) {
            const auto value = g.device.refused_submits() == refused ? v : 0;
            for (auto& receive : receipts) receive(value);
        }
        g.submitted[static_cast<int>(b.queue)] = v;
        batch_values[bi] = v;
        for (const std::uint32_t pi : b.passes)
            for (const Impl::Use& u : g.passes[pi].uses) {
                const Impl::Resource& r = g.resources[u.resource];
                if (r.transient && r.physical != 0xFFFFFFFFu) g.heap[r.physical].use_value[static_cast<int>(b.queue)] = v;
            }
    }
    for (const Impl::StateNote& n : g.state_notes) {
        const Impl::Resource& r = g.resources[n.resource];
        if (r.first == Impl::kNoPass) continue;
        *n.note = r.export_state;
        if (n.on_write) n.on_write();
    }
    g.state_notes.clear();
    ++g.frame;
}

core::json::Value FrameData::to_json() const {
    using core::json::Value;
    core::json::Object root;
    root.emplace_back("frame", Value(frame));
    root.emplace_back("transient", Value(static_cast<std::int64_t>(transient_count)));
    root.emplace_back("physical", Value(static_cast<std::int64_t>(physical_count)));
    root.emplace_back("barriers", Value(static_cast<std::int64_t>(barrier_count)));
    root.emplace_back("culled", Value(static_cast<std::int64_t>(culled_count)));
    core::json::Array ps;
    for (const PassStats& p : passes) {
        core::json::Object o;
        o.emplace_back("name", Value(p.name));
        o.emplace_back("queue", Value(p.queue == rhi::QueueType::Graphics ? "graphics" : p.queue == rhi::QueueType::Compute ? "compute" : "copy"));
        o.emplace_back("culled", Value(p.culled));
        o.emplace_back("batch", Value(static_cast<std::int64_t>(p.batch)));
        o.emplace_back("wave", Value(static_cast<std::int64_t>(p.wave)));
        o.emplace_back("gpu_ns", Value(p.gpu_ns));
        o.emplace_back("beside_ns", Value(p.beside_ns));
        o.emplace_back("barriers", Value(static_cast<std::int64_t>(p.barriers)));
        ps.emplace_back(std::move(o));
    }
    root.emplace_back("passes", Value(std::move(ps)));
    core::json::Array rs;
    for (const ResourceStats& r : resources) {
        core::json::Object o;
        o.emplace_back("name", Value(r.name));
        o.emplace_back("transient", Value(r.transient));
        o.emplace_back("texture", Value(r.texture));
        o.emplace_back("physical", Value(static_cast<std::int64_t>(r.physical == 0xFFFFFFFFu ? -1 : static_cast<std::int64_t>(r.physical))));
        o.emplace_back("first_pass", Value(static_cast<std::int64_t>(r.first_pass == 0xFFFFFFFFu ? -1 : static_cast<std::int64_t>(r.first_pass))));
        o.emplace_back("last_pass", Value(static_cast<std::int64_t>(r.last_pass)));
        o.emplace_back("culled", Value(r.culled));
        rs.emplace_back(std::move(o));
    }
    root.emplace_back("resources", Value(std::move(rs)));
    core::json::Array bs;
    for (const BatchStats& b : batches) {
        core::json::Object o;
        o.emplace_back("queue", Value(b.queue == rhi::QueueType::Graphics ? "graphics" : b.queue == rhi::QueueType::Compute ? "compute" : "copy"));
        o.emplace_back("first_pass", Value(static_cast<std::int64_t>(b.first_pass)));
        o.emplace_back("passes", Value(static_cast<std::int64_t>(b.pass_count)));
        o.emplace_back("waits", Value(b.waits_other_queue));
        bs.emplace_back(std::move(o));
    }
    root.emplace_back("batches", Value(std::move(bs)));
    return Value(std::move(root));
}

}  // namespace jage::rendergraph
