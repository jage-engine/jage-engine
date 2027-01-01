#include "jage/core/profile_stream.hpp"
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <span>
#include <string>
#include <tuple>
#include <thread>
#include <vector>

#include "jage/core/diagnostics.hpp"
#include "jage/core/profiler.hpp"
#include "jage/jobs/jobs.hpp"
#include "jage/platform/file.hpp"
#include "jage/platform/process.hpp"
#include "jage/platform/time.hpp"
#include "jage/rendergraph/graph.hpp"
#include "jage/rhi/gpu_runs.hpp"
#include "jage/rhi/shader_code.hpp"
#include "jage/shaders/compiler.hpp"
#include "jage/test/reference.hpp"
#include "jage/test/rhi.hpp"
#include "jage/test/test.hpp"
#if defined(JAGE_RHI_VULKAN)
#include "../../rhi/src/vulkan/device_vulkan.hpp"
#include "../../rhi/src/vulkan/vulkan_faults.hpp"
#endif
#include "../../rhi/tests/flat_shader.hpp"
#include "late_spans.hpp"

namespace rg = jage::rendergraph;
namespace r = jage::rhi;
namespace p = jage::platform;

namespace {
std::unique_ptr<r::Device> null_device() {
    r::DeviceDesc d;
    d.backend = r::Backend::Null;
    d.prefer_native = false;
    d.validation = true;
    return r::create_device(d);
}
const rg::PassStats& pass(const rg::FrameData& d, std::string_view name) {
    for (const rg::PassStats& ps : d.passes) if (ps.name == name) return ps;
    static rg::PassStats none{};
    return none;
}
const rg::ResourceStats& resource(const rg::FrameData& d, std::string_view name) {
    for (const rg::ResourceStats& rs : d.resources) if (rs.name == name) return rs;
    static rg::ResourceStats none{};
    return none;
}
// the null device behind a record of every submit's value and every wait of one queue for another
class WaitRecorder : public r::testing::ForwardingDevice {
public:
    struct Submit { r::QueueType queue; std::uint64_t value; };
    struct Wait { r::QueueType on; std::uint64_t value; std::size_t before; };
    WaitRecorder() : ForwardingDevice(null_device(), "wait-recorder") {}
    std::uint64_t submit(r::QueueType q, std::span<r::CommandList* const> l) override {
        const std::uint64_t v = ForwardingDevice::submit(q, l);
        submits.push_back({q, v});
        return v;
    }
    void queue_wait(r::QueueType waiting, r::QueueType on, std::uint64_t value) override {
        waits.push_back({on, value, submits.size()});
        ForwardingDevice::queue_wait(waiting, on, value);
    }
    std::uint64_t completed_value(r::QueueType q) const noexcept override { return std::min(ForwardingDevice::completed_value(q), completed_cap); }
    std::vector<Submit> submits;
    std::vector<Wait> waits;
    std::uint64_t completed_cap = ~std::uint64_t{0};  // a lower cap holds the submitted batches in flight
};
r::BufferHandle make_copy_buffer(r::Device& dev, std::uint64_t size) {
    r::BufferDesc bd;
    bd.size = size;
    bd.usage = r::BufferUsage::CopySource | r::BufferUsage::CopyDest;
    bd.memory = r::MemoryKind::Device;
    return dev.create_buffer(bd, {});
}
// Runs one three-pass frame for the frame-timer tests; set callbacks make the first pass prologue-only or the last epilogue-only.
void run_timer_frame(r::Device& dev, rg::Graph& g, const rg::PassFn& first_prologue = {}, const rg::PassFn& last_epilogue = {}) {
    dev.begin_frame();
    g.begin();
    for (const char* name : {"first", "second", "third"}) {
        rg::PassDesc pd;
        pd.name = name;
        pd.side_effects = true;
        if (std::string_view(name) == "first" && first_prologue) pd.prologue = first_prologue;
        else if (std::string_view(name) == "third" && last_epilogue) pd.epilogue = last_epilogue;
        else pd.execute = [](rg::PassContext&) {};
        (void)g.add_pass(std::move(pd));
    }
    JAGE_CHECK(g.compile());
    g.execute();
    dev.end_frame();
}
}  // namespace

JAGE_TEST(compile, a_failed_compile_notifies_only_its_own_declaration_once) {
    auto dev = null_device();
    rg::Graph g(*dev);
    int calls = 0;
    const auto notify = [&] { ++calls; };
    g.begin();
    g.on_compile_failure(notify);
    g.begin();
    g.on_compile_failure(notify);
    g.on_compile_failure(notify);
    JAGE_CHECK(!g.compile() && calls == 2);
    JAGE_CHECK(!g.compile() && calls == 2);
    g.begin();
    calls = 0;
    g.on_compile_failure(notify);
    rg::PassDesc pd;
    pd.name = "kept";
    pd.side_effects = true;
    pd.execute = [](rg::PassContext&) {};
    (void)g.add_pass(std::move(pd));
    JAGE_CHECK(g.compile() && calls == 0);
    g.begin();
    JAGE_CHECK(!g.compile() && calls == 0);
}

// A copy pass takes its two timestamps, each a blit encoder, only while a consumer reads the GPU times.
JAGE_TEST(compile, a_copy_pass_opens_no_timestamp_encoder_while_nobody_reads_the_gpu_times) {
    auto dev = null_device();
    JAGE_CHECK(dev->capabilities().timestamps);
    const r::BufferHandle a = make_copy_buffer(*dev, 256), b = make_copy_buffer(*dev, 256);
    rg::Graph g(*dev);
    auto frame = [&]() {
        dev->begin_frame();
        g.begin();
        const rg::BufferId ia = g.import_buffer(a, r::ResourceState::Common, "a");
        const rg::BufferId ib = g.import_buffer(b, r::ResourceState::Common, "b");
        rg::PassDesc pd;
        pd.name = "copy";
        pd.queue = r::QueueType::Copy;
        pd.reads = {rg::ResourceUse{ia, rg::Access::CopySource}};
        pd.writes = {rg::ResourceUse{ib, rg::Access::CopyDest}};
        pd.side_effects = true;
        pd.execute = [ia, ib](rg::PassContext& ctx) { ctx.list.copy_buffer(ctx.buffer(ia), 0, ctx.buffer(ib), 0, 256); };
        (void)g.add_pass(std::move(pd));
        JAGE_CHECK(g.compile());
        g.execute();
        const r::FrameStats st = dev->frame_stats();
        dev->end_frame();
        return st;
    };
    // nobody reads: the copy is the frame's only blit encoder
    const r::FrameStats quiet = frame();
    JAGE_CHECK(quiet.blit_encoders == 1 && quiet.render_encoders == 0 && quiet.compute_encoders == 0);
    {
        // a consumer attached: a timestamp before the copy and one after it
        const jage::core::ProfilerConsumer consumer;
        const r::FrameStats timed = frame();
        JAGE_CHECK(timed.blit_encoders == 3);
    }
    const r::FrameStats quiet_again = frame();
    JAGE_CHECK(quiet_again.blit_encoders == 1);
    // a graph told to time takes the timestamps without a consumer: the benches and tests that read the passes' gpu_ns
    g.set_gpu_timing(rg::GpuTiming::On);
    const r::FrameStats forced = frame();
    JAGE_CHECK(forced.blit_encoders == 3);
    dev->wait_idle();
    g.release();
    dev->destroy(a);
    dev->destroy(b);
}

// The owner's note is what the next frame imports the texture in: only a frame that ran and used the texture changes it.
JAGE_TEST(execute, a_state_note_holds_what_the_last_frame_that_ran_left_the_texture_in) {
    auto dev = null_device();
    rg::Graph g(*dev);
    r::TextureDesc td;
    td.width = 8;
    td.height = 8;
    td.usage = r::TextureUsage::Sampled | r::TextureUsage::CopyDest;
    const r::TextureHandle kept = dev->create_texture(td);
    r::ResourceState note = r::ResourceState::Common;
    int writes = 0;
    enum class Frame { Read, Written, Unused, Fails, Dropped, NeverRun };
    const auto after = [&](Frame kind) {
        g.begin();
        const rg::TextureId id = g.import_texture(kept, note, "kept");
        rg::PassDesc pd;
        pd.name = "user";
        pd.side_effects = true;
        pd.execute = [](rg::PassContext&) {};
        if (kind == Frame::Read) pd.reads = {rg::ResourceUse{id, rg::Access::ShaderRead}};
        else if (kind != Frame::Unused) pd.writes = {rg::ResourceUse{id, rg::Access::CopyDest}};
        if (kind == Frame::Fails) pd.reads.push_back(rg::ResourceUse{g.create_texture(td), rg::Access::ShaderRead});
        (void)g.add_pass(std::move(pd));
        g.export_resource(id, r::ResourceState::ShaderRead, note, [&] { ++writes; });
        if (kind == Frame::Dropped) return note;
        const bool compiled = g.compile();
        JAGE_CHECK(compiled == (kind != Frame::Fails));
        if (compiled && kind != Frame::NeverRun) g.execute();
        return note;
    };
    using enum r::ResourceState;
    for (const Frame kind : {Frame::Dropped, Frame::Fails, Frame::NeverRun, Frame::Unused}) JAGE_CHECK(after(kind) == Common);
    JAGE_CHECK(after(Frame::Read) == ShaderRead);
    for (const Frame kind : {Frame::Dropped, Frame::Fails, Frame::NeverRun, Frame::Unused}) JAGE_CHECK(after(kind) == ShaderRead);
    note = Common;
    JAGE_CHECK(writes == 0);
    JAGE_CHECK(after(Frame::Written) == ShaderRead && writes == 1);
    note = Common;
    (void)after(Frame::Dropped);
    g.release();
    JAGE_CHECK(note == Common && writes == 1);
    dev->destroy(kept);
}

// Bug: the times of a frame frames_in_flight back went to this frame's passes by index, so a frame with other passes than the
// timed one gave a pass the time of another; they now go by name and occurrence, and the timed frame's own list comes along.
JAGE_TEST(execute, a_pass_takes_the_gpu_time_of_its_own_name_when_the_passes_change) {
    auto dev = null_device();
    r::BufferDesc bd;
    bd.size = 64u << 20;
    bd.usage = r::BufferUsage::CopySource | r::BufferUsage::CopyDest;
    bd.memory = r::MemoryKind::Device;
    const r::BufferHandle a = dev->create_buffer(bd, {}), b = dev->create_buffer(bd, {});
    rg::Graph g(*dev);
    g.set_gpu_timing(rg::GpuTiming::On);
    auto frame = [&](bool both) {
        dev->begin_frame();
        g.begin();
        const rg::BufferId ia = g.import_buffer(a, r::ResourceState::Common, "a");
        const rg::BufferId ib = g.import_buffer(b, r::ResourceState::Common, "b");
        for (const char* name : {"first", "second"}) {
            if (!both && std::string(name) == "first") continue;
            rg::PassDesc pd;
            pd.name = name;
            pd.queue = r::QueueType::Copy;
            pd.reads = {rg::ResourceUse{ia, rg::Access::CopySource}};
            pd.writes = {rg::ResourceUse{ib, rg::Access::CopyDest}};
            pd.side_effects = true;
            // the first copies 64 MiB, the second 256 bytes: their times differ
            const std::uint64_t bytes = std::string(name) == "first" ? (64u << 20) : 256u;
            pd.execute = [ia, ib, bytes](rg::PassContext& ctx) { ctx.list.copy_buffer(ctx.buffer(ia), 0, ctx.buffer(ib), 0, bytes); };
            (void)g.add_pass(std::move(pd));
        }
        JAGE_CHECK(g.compile());
        g.execute();
        dev->end_frame();
    };
    const std::uint32_t fif = std::max(1u, dev->frames_in_flight());
    // frames with both passes, then frames with the second only, until the last frame with both is the timed one
    JAGE_CHECK(jage::core::start_profile_stream());
    std::uint64_t last_both = 0;
    for (std::uint32_t k = 0; k < 4 * fif; ++k) { frame(true); last_both = g.frame_data().frame; }
    bool checked = false;
    for (std::uint32_t k = 0; k < 2 * fif; ++k) {
        frame(false);
        const rg::FrameData& d = g.frame_data();
        if (d.timed_frame != last_both) continue;
        checked = true;
        JAGE_CHECK(d.timed.size() == 2 && d.timed[0].name == "first" && d.timed[1].name == "second");
        std::printf("    frame %llu timed: first %llu ns, second %llu ns\n", static_cast<unsigned long long>(d.timed_frame), static_cast<unsigned long long>(d.timed[0].gpu_ns), static_cast<unsigned long long>(d.timed[1].gpu_ns));
        JAGE_CHECK(d.timed[0].gpu_ns > d.timed[1].gpu_ns);
        JAGE_CHECK(d.passes.size() == 1 && d.passes[0].name == "second" && d.passes[0].gpu_ns == d.timed[1].gpu_ns);
    }
    jage::core::seal_profile_stream();
    jage::core::TracePacket sample;
    bool captured = false;
    while (jage::core::read_profile_packet(sample)) {
        if (sample.kind == jage::core::TraceKind::Gpu && sample.value == static_cast<std::int64_t>(last_both) &&
            std::string_view(sample.name) == "first" && sample.end > sample.start) captured = true;
    }
    jage::core::stop_profile_stream();
    JAGE_CHECK(captured);
    JAGE_CHECK(checked);
    dev->wait_idle();
    g.release();
    dev->destroy(a);
    dev->destroy(b);
}

// The frame timer without per-pass timing: one timestamp pair on the frame's first and last graphics pass, read frames in flight later.
JAGE_TEST(execute, the_frame_timer_times_a_frame_with_one_timestamp_pair) {
    auto dev = null_device();
    rg::Graph g(*dev);
    g.set_frame_timer(true);
    const std::uint32_t in_flight = std::max(1u, dev->frames_in_flight());
    for (std::uint32_t f = 0; f < in_flight; ++f) { run_timer_frame(*dev, g); JAGE_CHECK(g.frame_data().gpu_frame_ns == 0); }
    run_timer_frame(*dev, g);
    JAGE_CHECK(g.frame_data().gpu_frame_ns != 0 && g.frame_data().gpu_frame == 0);
    for (const rg::PassStats& p : g.frame_data().passes) JAGE_CHECK(p.gpu_ns == 0);
    // every pass timed: the span comes from the passes' own timestamps, no pair is written
    g.set_gpu_timing(rg::GpuTiming::On);
    for (std::uint32_t f = 0; f <= in_flight; ++f) run_timer_frame(*dev, g);
    JAGE_CHECK(g.frame_data().gpu_frame_ns != 0 && g.frame_data().gpu_frame == in_flight + 1);
    g.set_gpu_timing(rg::GpuTiming::Auto);
    g.set_frame_timer(false);
    run_timer_frame(*dev, g);
    JAGE_CHECK(g.frame_data().gpu_frame_ns == 0);
    dev->wait_idle();
    g.release();
}

namespace {
// Frames of 15 ms without a pause, each with a first pass that begins 7 ms before the frame before is done: the stamps of `run_timer_frame`'s three passes,
// or of the frame timer's pair, and, with `spans`, the frame's runs.
class OverlappingFrames final : public r::testing::ForwardingDevice {
public:
    explicit OverlappingFrames(bool spans) : ForwardingDevice(null_device(), "overlapping-frames"), span_caps_(ForwardingDevice::capabilities()) { span_caps_.frame_gpu_span = spans; }
    const r::Capabilities& capabilities() const noexcept override { return span_caps_; }
    static constexpr std::uint64_t kMs = 1'000'000, kPeriod = 15 * kMs, kEarly = 7 * kMs;
    void end_frame() override {
        const std::uint64_t f = frame_index(), at = begin_of(ended_++);
        ForwardingDevice::end_frame();
        runs_.begin(f);
        runs_.end(f, r::GpuRun{static_cast<std::int64_t>(at - kEarly), static_cast<std::int64_t>(at + kPeriod)});
    }
    bool resolve_timestamps(r::QueryPoolHandle, std::span<std::uint64_t> out) override {
        const std::uint64_t at = begin_of(resolved++);
        const std::uint64_t stamps[] = {at - kEarly, at + kMs, at + kMs / 2, at + 9 * kMs, at + 9 * kMs, at + kPeriod}, pair[] = {stamps[0], stamps[5]};
        for (std::size_t i = 0; i < out.size(); ++i) out[i] = out.size() == 2 ? pair[i] : i < 6 ? stamps[i] : 0;
        return true;
    }
    bool frame_gpu_span(std::uint64_t f, std::uint64_t& ns) const override { return runs_.time(f, ns); }
    bool earlier_gpu_runs(std::uint64_t f, std::vector<r::GpuRun>& merged) const override { return runs_.earlier(f, merged); }
    std::uint64_t resolved = 0, restart = ~std::uint64_t{0};  // from frame `restart` on the clock counts from its beginning again

private:
    std::uint64_t begin_of(std::uint64_t k) const { return 100 * kMs + (k < restart ? 100 : 0) * 1000 * kMs + k * kPeriod; }
    r::Capabilities span_caps_;
    r::FrameRuns runs_;
    std::uint64_t ended_ = 0;
};
}  // namespace

// Bug: passes that wait for the frame before or run beside it counted that time as their own, and so did the frame, on a device with a span and on one without.
JAGE_TEST(execute, frames_that_overlap_count_their_shared_time_once_and_a_pass_says_how_much_of_it_is_shared) {
    using Dev = OverlappingFrames;
    for (const bool spans : {true, false}) for (const bool passes : {true, false}) {
        Dev dev(spans);
        rg::Graph g(dev);
        g.set_frame_timer(true);
        g.set_gpu_timing(passes ? rg::GpuTiming::On : rg::GpuTiming::Off);
        std::uint64_t frames = 0, sum = 0, own = 0;
        for (std::uint32_t f = 0; f < 60; ++f) {
            run_timer_frame(dev, g);
            const rg::FrameData& d = g.frame_data();
            if (d.gpu_frame_ns == 0) continue;
            ++frames;
            sum += d.gpu_frame_ns;
            own += d.gpu_own_ns;
            JAGE_CHECK(d.gpu_frame_ns == Dev::kPeriod + (frames == 1 ? Dev::kEarly : 0));
            if (!passes) continue;
            const rg::PassStats& first = pass(d, "first");
            JAGE_CHECK(first.gpu_ns == Dev::kEarly + Dev::kMs && first.beside_ns == (frames == 1 ? 0 : Dev::kEarly));
            JAGE_CHECK(pass(d, "second").gpu_ns == 17 * Dev::kMs / 2 && pass(d, "second").beside_ns == 0 && pass(d, "third").beside_ns == 0 && d.gpu_own_ns == d.gpu_frame_ns);
        }
        const std::uint64_t passed = frames * Dev::kPeriod + Dev::kEarly;
        std::printf("    %s, %s timed: %llu frames in %llu ms, their GPU times %llu ms\n", spans ? "device spans" : "stamps alone", passes ? "every pass" : "the frame", static_cast<unsigned long long>(frames),
                    static_cast<unsigned long long>(passed / Dev::kMs), static_cast<unsigned long long>(sum / Dev::kMs));
        JAGE_CHECK(frames >= 57 && sum == passed && own == (passes ? passed : 0));
        g.release();
    }
    // a clock that begins anew does not leave the frames after it without a time
    Dev dev(false);
    dev.restart = 20;
    rg::Graph g(dev);
    g.set_frame_timer(true);
    for (std::uint32_t f = 0; f < 40; ++f) {
        run_timer_frame(dev, g);
        if (g.frame_data().gpu_frame_ns != 0) JAGE_CHECK(g.frame_data().gpu_frame_ns == Dev::kPeriod + (dev.resolved == 1 || dev.resolved == 21 ? Dev::kEarly : 0));
    }
    JAGE_CHECK(dev.resolved > 21);
    g.release();
}

JAGE_TEST(execute, late_spans_arrive_once_in_graph_order) {
    rg::testing::LateSpans dev;
    rg::Graph g(dev);
    g.set_frame_timer(true);
    g.set_gpu_timing(rg::GpuTiming::On);
    std::uint64_t next = 0;
    for (unsigned i = 0; i < 36; ++i) {
        run_timer_frame(dev, g);
        const auto& d = g.frame_data();
        if (d.gpu_frame_ns == 0) continue;
        JAGE_CHECK(d.gpu_frame == next && d.gpu_frame_ns == 9'000'000 + next);
        ++next;
    }
    std::printf("    one and two frames late: %llu spans in 36 frames\n", static_cast<unsigned long long>(next));
    JAGE_CHECK(next == 32);
}

JAGE_TEST(execute, an_empty_device_frame_does_not_delay_the_next_reading) {
    rg::testing::LateSpans dev(true);
    rg::Graph g(dev);
    g.set_frame_timer(true);
    for (unsigned i = 0; i < 5; ++i) {
        run_timer_frame(dev, g);
        const auto& d = g.frame_data();
        if (i == 3) JAGE_CHECK(d.gpu_frame == 0 && d.gpu_frame_ns == 9'000'000);
        else if (i == 4) JAGE_CHECK(d.gpu_frame == 2 && d.gpu_frame_ns == 9'000'002);
        else JAGE_CHECK(d.gpu_frame_ns == 0);
    }
}

// Bug: on Direct3D 12 the frame timer held its own graph's passes alone. A game's further cameras were missing from the frame's time, by which the first start
// picks the quality. Every camera is a graph of its own with the same copies; the first graph reads the time.
JAGE_TEST(execute, the_frame_timer_counts_the_graph_of_every_camera) {
    r::DeviceDesc dd;
    dd.validation = true;
    std::unique_ptr<r::Device> dev = jage::test::create_native_device(dd, "frame time of several cameras");
    if (!dev) return;
    if (!dev->capabilities().timestamps && !dev->capabilities().frame_gpu_span) { std::printf("    the device has no GPU times: not checked\n"); return; }
    constexpr std::uint32_t kCameras = 3, kFrames = 40, kWarm = 8;
    const bool software = dev->capabilities().software;
    const std::uint32_t copies = software ? 2 : 8;
    r::BufferDesc bd;
    bd.size = software ? 4u << 20 : 16u << 20;
    bd.usage = r::BufferUsage::CopySource | r::BufferUsage::CopyDest;
    bd.memory = r::MemoryKind::Device;
    bd.name = "camera-copies";
    std::vector<r::BufferHandle> from, to;
    std::vector<std::unique_ptr<rg::Graph>> graphs;
    for (std::uint32_t c = 0; c < kCameras; ++c) {
        from.push_back(dev->create_buffer(bd));
        to.push_back(dev->create_buffer(bd));
        graphs.push_back(std::make_unique<rg::Graph>(*dev));
        graphs.back()->set_gpu_timing(rg::GpuTiming::Off);
    }
    graphs[0]->set_frame_timer(true);
    double median[kCameras + 1] = {};
    std::uint64_t first = 0;
    for (const std::uint32_t cameras : {kCameras, 1u, 2u, kCameras}) {  // the first round brings the GPU to its clock
        std::vector<std::uint64_t> times;
        const auto collect = [&](std::uint64_t frame, std::uint64_t ns) {
            if (ns == 0 || frame < first + kWarm) return;
            JAGE_CHECK(frame == first + kWarm + times.size());
            times.push_back(ns);
        };
        const auto start = std::chrono::steady_clock::now();
        for (std::uint32_t f = 0; f < kFrames; ++f) {
            dev->begin_frame();
            for (std::uint32_t c = 0; c < cameras; ++c) {
                rg::Graph& g = *graphs[c];
                g.begin();
                const rg::BufferId src = g.import_buffer(from[c], r::ResourceState::Common, "from"), dst = g.import_buffer(to[c], r::ResourceState::Common, "to");
                rg::PassDesc pd;
                pd.name = "camera";
                pd.reads = {rg::ResourceUse{src, rg::Access::CopySource}};
                pd.writes = {rg::ResourceUse{dst, rg::Access::CopyDest}};
                pd.side_effects = true;
                pd.prologue = [src, dst, copies, bytes = bd.size](rg::PassContext& ctx) { for (std::uint32_t i = 0; i < copies; ++i) ctx.list.copy_buffer(ctx.buffer(src), 0, ctx.buffer(dst), 0, bytes); };
                pd.execute = [](rg::PassContext&) {};
                (void)g.add_pass(std::move(pd));
                JAGE_CHECK(g.compile());
                g.execute();
            }
            dev->end_frame();
            const auto& data = graphs[0]->frame_data();
            collect(data.gpu_frame, data.gpu_frame_ns);
        }
        JAGE_CHECK(times.size() >= kFrames - kWarm - r::FrameRuns::kReadable);
        dev->wait_idle();
        for (const auto& t : graphs[0]->drain_frame_times()) collect(t.frame, t.ns);
        JAGE_CHECK(graphs[0]->drain_frame_times().empty());
        first += kFrames;
        const std::uint64_t passed = static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - start).count());
        JAGE_CHECK(times.size() == kFrames - kWarm);
        if (times.empty()) break;
        std::uint64_t sum = 0;
        for (const std::uint64_t ns : times) sum += ns;
        std::sort(times.begin(), times.end());
        median[cameras] = static_cast<double>(times[times.size() / 2]) / 1e6;
        std::printf("    %u camera(s): a frame %.3f ms, %zu frames %.2f ms, passed %.2f ms\n", cameras, median[cameras], times.size(), static_cast<double>(sum) / 1e6, static_cast<double>(passed) / 1e6);
        JAGE_CHECK(sum <= passed);
    }
    JAGE_CHECK(median[1] > 0 && median[2] > 1.4 * median[1] && median[3] > 1.2 * median[2]);
    for (std::uint32_t c = 0; c < kCameras; ++c) {
        graphs[c]->release();
        dev->destroy(from[c]);
        dev->destroy(to[c]);
    }
    dev->wait_idle();
}

// A prologue-only first pass or epilogue-only last pass still receives the frame timer's stamps on both the pair and the pass path.
JAGE_TEST(execute, the_frame_timer_times_a_frame_whose_first_pass_records_only_a_prologue) {
    auto dev = null_device();
    const r::BufferHandle a = make_copy_buffer(*dev, 256), b = make_copy_buffer(*dev, 256);
    const rg::PassFn copy = [a, b](rg::PassContext& ctx) { ctx.list.copy_buffer(a, 0, b, 0, 256); };
    const std::uint32_t in_flight = std::max(1u, dev->frames_in_flight());
    auto check_end = [&](const rg::PassFn& first_prologue, const rg::PassFn& last_epilogue) {
        rg::Graph g(*dev);
        g.set_frame_timer(true);
        for (std::uint32_t f = 0; f < in_flight; ++f) { run_timer_frame(*dev, g, first_prologue, last_epilogue); JAGE_CHECK(g.frame_data().gpu_frame_ns == 0); }
        run_timer_frame(*dev, g, first_prologue, last_epilogue);
        JAGE_CHECK(g.frame_data().gpu_frame_ns != 0);
        g.set_gpu_timing(rg::GpuTiming::On);
        for (std::uint32_t f = 0; f <= in_flight; ++f) run_timer_frame(*dev, g, first_prologue, last_epilogue);
        JAGE_CHECK(g.frame_data().gpu_frame_ns != 0);
        dev->wait_idle();
        g.release();
    };
    check_end(copy, {});
    check_end({}, copy);
    dev->destroy(a);
    dev->destroy(b);
}

// A pass that records only a prologue is timed around its prologue work when per-pass GPU timing is enabled.
JAGE_TEST(execute, a_pass_that_records_only_a_prologue_has_a_gpu_time) {
    auto dev = null_device();
    constexpr std::uint64_t kBytes = 8u << 20;
    const r::BufferHandle a = make_copy_buffer(*dev, kBytes), b = make_copy_buffer(*dev, kBytes);
    const rg::PassFn copy = [a, b](rg::PassContext& ctx) { ctx.list.copy_buffer(a, 0, b, 0, kBytes); };
    rg::Graph g(*dev);
    g.set_gpu_timing(rg::GpuTiming::On);
    const std::uint32_t in_flight = std::max(1u, dev->frames_in_flight());
    for (std::uint32_t f = 0; f <= in_flight; ++f) run_timer_frame(*dev, g, copy);
    JAGE_CHECK(pass(g.frame_data(), "first").gpu_ns > 0);
    dev->wait_idle();
    g.release();
    dev->destroy(a);
    dev->destroy(b);
}

// A copy pass using two mips of one texture it is not the last user of, both in a state the copy queue cannot leave, runs on graphics; none hoisted.
JAGE_TEST(compile, a_copy_pass_using_one_texture_twice_runs_on_graphics_with_both_copy_states) {
    auto dev = null_device();
    r::TextureDesc td;
    td.width = td.height = 8;
    td.mips = 2;
    td.format = r::Format::RGBA8Unorm;
    td.usage = r::TextureUsage::Storage | r::TextureUsage::CopySource | r::TextureUsage::CopyDest;
    td.name = "twice";
    const r::TextureHandle tex = dev->create_texture(td);
    rg::Graph g(*dev);
    dev->begin_frame();
    g.begin();
    const rg::TextureId t = g.import_texture(tex, r::ResourceState::Common, "twice");
    rg::PassDesc fill;
    fill.name = "fill";
    fill.writes = {rg::ResourceUse{t, rg::Access::ShaderWrite}};
    fill.side_effects = true;
    fill.execute = [](rg::PassContext&) {};
    (void)g.add_pass(std::move(fill));
    rg::PassDesc copy;
    copy.name = "mip-to-mip";
    copy.queue = r::QueueType::Copy;
    copy.reads = {rg::ResourceUse{t, rg::Access::CopySource, r::TextureRange{0, 1, 0, r::kRemaining}}};
    copy.writes = {rg::ResourceUse{t, rg::Access::CopyDest, r::TextureRange{1, 1, 0, r::kRemaining}}};
    copy.side_effects = true;
    copy.execute = [](rg::PassContext&) {};
    (void)g.add_pass(std::move(copy));
    rg::PassDesc sample;
    sample.name = "sample";
    sample.reads = {rg::ResourceUse{t, rg::Access::ShaderRead}};
    sample.side_effects = true;
    sample.execute = [](rg::PassContext&) {};
    (void)g.add_pass(std::move(sample));
    JAGE_CHECK(g.compile());
    const std::vector<rg::PassStats>& ps = g.frame_data().passes;
    JAGE_CHECK(ps.size() == 3);
    if (ps.size() == 3) {
        std::printf("    fill %u barriers; mip-to-mip on %s, %u barriers\n", ps[0].barriers, ps[1].queue == r::QueueType::Graphics ? "graphics" : "another queue", ps[1].barriers);
        JAGE_CHECK(ps[1].queue == r::QueueType::Graphics && ps[0].barriers == 1 && ps[1].barriers == 2);  // nothing hoisted; the copy moves both mips
    }
    g.release();
    dev->end_frame();
    dev->destroy(tex);
}

// Acceptance (manual 09, "Transient attachments"): an attachment of one pass that is cleared or not loaded, not stored and read by
// nothing else is made transient; a stored, loaded, sampled or second-pass target and a resolve target are not.
JAGE_TEST(compile, an_attachment_that_never_leaves_its_pass_is_made_transient) {
    auto dev = null_device();
    rg::Graph g(*dev);
    dev->begin_frame();
    g.begin();
    r::TextureDesc ms;
    ms.width = ms.height = 16;
    ms.samples = 4;
    ms.usage = r::TextureUsage::RenderTarget;
    ms.name = "msaa";
    r::TextureDesc ds = ms;
    ds.format = r::Format::D32Float;
    ds.usage = r::TextureUsage::DepthStencil;
    ds.name = "depth";
    r::TextureDesc single = ms;
    single.samples = 1;
    single.usage = r::TextureUsage::RenderTarget | r::TextureUsage::Sampled;
    single.name = "resolved";
    const rg::TextureId msaa = g.create_texture(ms), depth = g.create_texture(ds), resolved = g.create_texture(single);
    r::TextureDesc stored_desc = ms; stored_desc.name = "stored";
    r::TextureDesc loaded_desc = ms; loaded_desc.name = "loaded";
    r::TextureDesc twice_desc = ds; twice_desc.name = "depth-twice";
    const rg::TextureId stored = g.create_texture(stored_desc), loaded = g.create_texture(loaded_desc), twice = g.create_texture(twice_desc);
    auto pass = [&](const char* name, std::vector<rg::PassAttachment> colors, rg::PassDepth d) {
        rg::PassDesc pd;
        pd.name = name;
        pd.colors = std::move(colors);
        pd.depth = d;
        pd.side_effects = true;
        pd.execute = [](rg::PassContext&) {};
        (void)g.add_pass(std::move(pd));
    };
    rg::PassAttachment a;
    a.texture = msaa;
    a.resolve = resolved;
    a.store = r::StoreOp::DontCare;
    rg::PassDepth d;
    d.texture = depth;
    d.store = r::StoreOp::DontCare;
    pass("forward", {a}, d);
    rg::PassAttachment s = a;
    s.texture = stored;
    s.resolve = {};
    s.store = r::StoreOp::Store;
    rg::PassDepth first;
    first.texture = twice;
    first.store = r::StoreOp::DontCare;
    pass("first", {s}, first);
    rg::PassAttachment l = s;
    l.texture = loaded;
    l.load = r::LoadOp::Load;
    l.store = r::StoreOp::DontCare;
    rg::PassDepth second = first;
    second.load = r::LoadOp::Load;
    pass("second", {l}, second);
    r::TextureDesc twice_cleared_desc = ms; twice_cleared_desc.name = "cleared-twice";
    r::TextureDesc ro_desc = ds; ro_desc.name = "depth-read-only";
    r::TextureDesc exported_desc = ms; exported_desc.name = "exported";
    r::TextureDesc extra_desc = ms; extra_desc.name = "extra-usage"; extra_desc.usage |= r::TextureUsage::CopySource;
    r::TextureDesc culled_desc = ms; culled_desc.name = "culled-reader";
    const rg::TextureId cleared_twice = g.create_texture(twice_cleared_desc), ro = g.create_texture(ro_desc), exported = g.create_texture(exported_desc);
    const rg::TextureId extra = g.create_texture(extra_desc), culled = g.create_texture(culled_desc);
    rg::PassAttachment dc = a;
    dc.resolve = {};
    dc.texture = cleared_twice;
    pass("clear-a", {dc}, {});
    pass("clear-b", {dc}, {});
    rg::PassDepth rod;
    rod.texture = ro;
    pass("depth-writer", {}, rod);
    rod.read_only = true;
    rod.load = r::LoadOp::Load;
    rod.store = r::StoreOp::DontCare;
    dc.texture = exported;
    pass("exporter", {dc}, rod);
    g.export_resource(exported, r::ResourceState::RenderTarget);
    dc.texture = extra;
    pass("extra", {dc}, {});
    rg::PassDesc only_culled;
    only_culled.name = "culled";
    rg::PassAttachment cu = dc;
    cu.texture = culled;
    only_culled.colors = {cu};
    only_culled.execute = [](rg::PassContext&) {};
    (void)g.add_pass(std::move(only_culled));
    rg::PassDesc reader;
    reader.name = "reader";
    reader.reads = {rg::ResourceUse{resolved, rg::Access::ShaderRead}};
    reader.side_effects = true;
    reader.execute = [](rg::PassContext&) {};
    (void)g.add_pass(std::move(reader));
    JAGE_CHECK(g.compile());
    g.execute();
    dev->end_frame();
    std::map<std::string, bool> marked;
    for (const rg::ResourceStats& rs : g.frame_data().resources) marked[rs.name] = rs.attachment_only;
    JAGE_CHECK(marked["msaa"] && marked["depth"]);
    JAGE_CHECK(!marked["resolved"] && !marked["stored"] && !marked["loaded"] && !marked["depth-twice"]);
    JAGE_CHECK(!marked["cleared-twice"] && !marked["depth-read-only"] && !marked["exported"] && !marked["extra-usage"] && !marked["culled-reader"]);
    dev->wait_idle();
    g.release();
}

namespace {
// a forward pass that stores its multisampled colour and a resolve-only pass after it, its resolve read by a later pass
struct FoldResult { std::uint32_t folded = 0; bool msaa = false, resolved = false; };
FoldResult fold_run(bool fold) {
    auto dev = null_device();
    rg::Graph g(*dev);
    g.set_fold_resolves(fold);
    dev->begin_frame();
    g.begin();
    r::TextureDesc ms;
    ms.width = ms.height = 16;
    ms.samples = 4;
    ms.usage = r::TextureUsage::RenderTarget;
    ms.name = "msaa";
    r::TextureDesc single = ms;
    single.samples = 1;
    single.usage = r::TextureUsage::RenderTarget | r::TextureUsage::Sampled;
    single.name = "resolved";
    const rg::TextureId msaa = g.create_texture(ms), resolved = g.create_texture(single);
    rg::PassDesc forward;
    forward.name = "forward";
    rg::PassAttachment a;
    a.texture = msaa;
    a.store = r::StoreOp::Store;
    forward.colors = {a};
    forward.execute = [](rg::PassContext&) {};
    (void)g.add_pass(std::move(forward));
    rg::PassDesc resolve;
    resolve.name = "forward-resolve";
    resolve.resolve_only = true;
    rg::PassAttachment ra;
    ra.texture = msaa;
    ra.load = r::LoadOp::Load;
    ra.store = r::StoreOp::DontCare;
    ra.resolve = resolved;
    resolve.colors = {ra};
    resolve.execute = [](rg::PassContext&) {};
    (void)g.add_pass(std::move(resolve));
    rg::PassDesc reader;
    reader.name = "reader";
    reader.reads = {rg::ResourceUse{resolved, rg::Access::ShaderRead}};
    reader.side_effects = true;
    reader.execute = [](rg::PassContext&) {};
    (void)g.add_pass(std::move(reader));
    FoldResult out;
    JAGE_CHECK(g.compile());
    g.execute();
    dev->end_frame();
    out.folded = g.frame_data().folded_count;
    for (const rg::ResourceStats& rs : g.frame_data().resources) {
        if (rs.name == "msaa") out.msaa = rs.attachment_only;
        if (rs.name == "resolved") out.resolved = rs.attachment_only;
    }
    dev->wait_idle();
    g.release();
    return out;
}
}  // namespace

// Acceptance (manual 09, "Resolve folding", "Transient attachments"): folding runs before the attachment analysis, so a folded
// resolve leaves the multisampled colour an attachment of one pass, stored DontCare: transient; its resolve target is not.
JAGE_TEST(compile, a_folded_resolve_leaves_its_multisampled_attachment_transient) {
    const FoldResult on = fold_run(true), off = fold_run(false);
    std::printf("    folding on: %u folded, msaa transient %d, resolve target %d; off: msaa transient %d\n", on.folded, on.msaa ? 1 : 0, on.resolved ? 1 : 0, off.msaa ? 1 : 0);
    JAGE_CHECK(on.folded == 1 && on.msaa && !on.resolved);
    JAGE_CHECK(off.folded == 0 && !off.msaa);
}

namespace {
void count_errors(const jage::core::Diagnostic& d, void* user) {
    if (d.severity == jage::core::Severity::Error) ++*static_cast<int*>(user);
}
}  // namespace

JAGE_TEST(execute, a_graphics_prefix_reports_the_batch_fence_once_and_an_abandoned_one_never_runs) {
    auto dev = null_device();
    rg::Graph graph(*dev);
    const auto a = make_copy_buffer(*dev, 256), b = make_copy_buffer(*dev, 256);
    const auto caller = std::this_thread::get_id();
    bool receipt_on_caller = false;
    bool prefix_first = false;
    int records = 0, replies = 0;
    std::uint64_t value = 0;
    const auto add = [&] {
        graph.prepend_graphics([&](r::CommandList& list) {
            ++records;
            list.copy_buffer(a, 0, b, 0, 256);
            return [&](std::uint64_t fence) {
                ++replies;
                value = fence;
                receipt_on_caller = std::this_thread::get_id() == caller;
            };
        });
    };
    const auto run = [&] {
        records = replies = 0;
        receipt_on_caller = false;
        graph.begin();
        add();
        for (int i = 0; i < 2; ++i) {
            dev->begin_frame();
            graph.begin();
            if (i == 0) add();
            rg::PassDesc pass;
            pass.name = "work";
            pass.side_effects = true;
            pass.execute = [&](rg::PassContext&) {
                if (i == 0 && !jage::jobs::started()) prefix_first = records == 1;
            };
            (void)graph.add_pass(std::move(pass));
            JAGE_CHECK(graph.compile());
            graph.execute();
            if (i == 0) JAGE_CHECK(value != 0 && value == graph.submitted(r::QueueType::Graphics));
            dev->end_frame();
        }
        JAGE_CHECK(records == 1 && replies == 1 && receipt_on_caller);
        if (!jage::jobs::started()) JAGE_CHECK(prefix_first);
    };
    run();
    {
        jage::jobs::ScopedStart pool(4);
        run();
    }
    dev->wait_idle();
    graph.release();
    dev->destroy(a);
    dev->destroy(b);
}

// A pass's prologue and epilogue record in its command list outside its render pass: a copy there is legal, before and after the draw.
JAGE_TEST(execute, the_prologue_and_epilogue_record_outside_the_render_pass) {
    auto dev = null_device();
    const r::BufferHandle a = make_copy_buffer(*dev, 256), b = make_copy_buffer(*dev, 256);
    r::TextureDesc td;
    td.width = td.height = 8;
    td.format = r::Format::RGBA8Unorm;
    td.usage = r::TextureUsage::RenderTarget;
    const r::TextureHandle t = dev->create_texture(td);
    int errors = 0;
    void* before_user = nullptr;
    const jage::core::DiagnosticSink before = jage::core::diagnostic_sink(&before_user);
    jage::core::set_diagnostic_sink(&count_errors, &errors);
    std::vector<std::string> order;
    rg::Graph g(*dev);
    dev->begin_frame();
    g.begin();
    const rg::TextureId target = g.import_texture(t, r::ResourceState::Common, "target");
    rg::PassDesc pd;
    pd.name = "draw";
    rg::PassAttachment at;
    at.texture = target;
    at.load = r::LoadOp::Clear;
    pd.colors = {at};
    pd.side_effects = true;
    pd.prologue = [&](rg::PassContext& ctx) { ctx.list.copy_buffer(a, 0, b, 0, 256); order.emplace_back("prologue"); };
    pd.execute = [&](rg::PassContext&) { order.emplace_back("execute"); };
    pd.epilogue = [&](rg::PassContext& ctx) { ctx.list.copy_buffer(b, 0, a, 0, 256); order.emplace_back("epilogue"); };
    (void)g.add_pass(std::move(pd));
    JAGE_CHECK(g.compile());
    g.execute();
    dev->end_frame();
    dev->wait_idle();
    jage::core::set_diagnostic_sink(before, before_user);
    JAGE_CHECK(order == (std::vector<std::string>{"prologue", "execute", "epilogue"}) && errors == 0);
    g.release();
    dev->destroy(t);
    dev->destroy(a);
    dev->destroy(b);
}

// Copies on the graphics queue record bare, outside a compute pass, and the graph orders a copy after the copy that wrote what it reads.
JAGE_TEST(execute, copies_on_the_graphics_queue_record_bare_with_a_barrier_between_a_copy_and_the_copy_after_it) {
    auto dev = null_device();
    r::TextureDesc td;
    td.width = 8; td.height = 1;
    td.format = r::Format::R32Float;
    td.usage = r::TextureUsage::CopySource | r::TextureUsage::CopyDest;
    std::vector<float> texels(8);
    for (std::size_t x = 0; x < texels.size(); ++x) texels[x] = static_cast<float>(x);
    const r::TextureHandle t = dev->create_texture(td, std::span(reinterpret_cast<const std::uint8_t*>(texels.data()), texels.size() * sizeof(float)));
    r::BufferDesc bd;
    bd.size = r::texture_copy_pitch(8 * sizeof(float));
    bd.memory = r::MemoryKind::Readback;
    bd.usage = r::BufferUsage::CopyDest;
    const r::BufferHandle readback = dev->create_buffer(bd, {});
    int errors = 0;
    void* before_user = nullptr;
    const jage::core::DiagnosticSink before = jage::core::diagnostic_sink(&before_user);
    jage::core::set_diagnostic_sink(&count_errors, &errors);
    rg::Graph g(*dev);
    dev->begin_frame();
    g.begin();
    const rg::TextureId tile = g.import_texture(t, r::ResourceState::Common, "tile");
    const rg::TextureId scratch = g.create_texture(td);
    // the tile's texels 2 to 7 out into the scratch's corner and back two texels to the left: the two copies overlap in the tile
    for (int leg = 0; leg < 2; ++leg) {
        rg::PassDesc pd;
        pd.name = leg == 0 ? "out" : "back";
        pd.reads = {rg::ResourceUse{leg == 0 ? tile : scratch, rg::Access::CopySource}};
        pd.writes = {rg::ResourceUse{leg == 0 ? scratch : tile, rg::Access::CopyDest}};
        pd.execute = [tile, scratch, leg](rg::PassContext& ctx) {
            r::TextureRegion a, b;
            a.x = leg == 0 ? 2 : 0; a.width = 6; a.height = 1;
            b.width = 6; b.height = 1;
            if (leg == 0) ctx.list.copy_texture(ctx.texture(tile), a, ctx.texture(scratch), b);
            else ctx.list.copy_texture(ctx.texture(scratch), b, ctx.texture(tile), a);
        };
        (void)g.add_pass(std::move(pd));
    }
    rg::PassDesc rd;
    rd.name = "read";
    rd.reads = {rg::ResourceUse{tile, rg::Access::CopySource}};
    rd.side_effects = true;
    rd.execute = [tile, readback](rg::PassContext& ctx) { r::TextureRegion all; ctx.list.copy_texture_to_buffer(ctx.texture(tile), all, readback, 0, r::texture_copy_pitch(8 * sizeof(float))); };
    (void)g.add_pass(std::move(rd));
    JAGE_CHECK(g.compile());
    g.execute();
    const r::FrameStats st = dev->frame_stats();
    dev->end_frame();
    dev->wait_idle();
    jage::core::set_diagnostic_sink(before, before_user);
    const rg::FrameData& d = g.frame_data();
    std::vector<float> got(8, -1.0f);
    if (const void* m = dev->map(readback)) { std::memcpy(got.data(), m, got.size() * sizeof(float)); dev->unmap(readback); }
    const std::vector<float> want{2, 3, 4, 5, 6, 7, 6, 7};
    std::printf("    %u compute and %u blit encoders, barriers out %u, back %u, read %u; %d errors; tile %g %g %g %g %g %g %g %g\n", st.compute_encoders, st.blit_encoders, pass(d, "out").barriers, pass(d, "back").barriers,
                pass(d, "read").barriers, errors, static_cast<double>(got[0]), static_cast<double>(got[1]), static_cast<double>(got[2]), static_cast<double>(got[3]), static_cast<double>(got[4]),
                static_cast<double>(got[5]), static_cast<double>(got[6]), static_cast<double>(got[7]));
    // out: the scratch to CopyDest and the tile to CopySource; back: the scratch to CopySource after its write, the tile to CopyDest after its read
    JAGE_CHECK(st.compute_encoders == 0 && errors == 0 && got == want);
    JAGE_CHECK(pass(d, "out").queue == r::QueueType::Graphics && pass(d, "back").queue == r::QueueType::Graphics && pass(d, "out").barriers == 2 && pass(d, "back").barriers == 2 && pass(d, "read").barriers == 1);
    g.release();
    dev->destroy(t);
    dev->destroy(readback);
}

JAGE_TEST(compile, culling_aliasing_barriers_and_async_batches) {
    auto dev = null_device();
    const rg::TestGraphResult res = rg::run_test_graph(*dev, false);
    JAGE_CHECK(res.compiled);
    const rg::FrameData& d = res.data;
    // culling: the debug pass and its target
    JAGE_CHECK(pass(d, "debug").culled && !pass(d, "post").culled && !pass(d, "shadow").culled && d.culled_count == 1);
    JAGE_CHECK(resource(d, "debug-target").culled && !resource(d, "lit").culled);
    // aliasing: post-depth reuses the shadow map's physical texture
    JAGE_CHECK(resource(d, "post-depth").physical == resource(d, "shadow").physical);
    JAGE_CHECK(resource(d, "scene-depth").physical != resource(d, "shadow").physical);  // overlapping lifetimes
    JAGE_CHECK(d.transient_count == 6 && d.physical_count == 5);
    // Barriers: scene-depth->ShaderRead is hoisted out of the compute pass (depth states are graphics-queue only).
    JAGE_CHECK(pass(d, "shadow").barriers == 1);
    JAGE_CHECK(pass(d, "color").barriers == 4);
    JAGE_CHECK(pass(d, "light-cull").barriers == 1);
    JAGE_CHECK(pass(d, "lighting").barriers == 3);
    JAGE_CHECK(pass(d, "post").barriers == 4);
    JAGE_CHECK(d.barrier_count == 13);
    // async compute: three batches, the compute batch waits for graphics, the last graphics batch waits for compute
    JAGE_CHECK(d.batches.size() == 3);
    JAGE_CHECK(d.batches[0].queue == r::QueueType::Graphics && d.batches[0].pass_count == 2 && !d.batches[0].waits_other_queue);
    JAGE_CHECK(d.batches[1].queue == r::QueueType::Compute && d.batches[1].pass_count == 1 && d.batches[1].waits_other_queue);
    JAGE_CHECK(d.batches[2].queue == r::QueueType::Graphics && d.batches[2].pass_count == 2 && d.batches[2].waits_other_queue);
    JAGE_CHECK(pass(d, "light-cull").batch == 1 && pass(d, "post").batch == 2);
    // the frame data serialises
    const std::string json = jage::core::json::write(d.to_json());
    JAGE_CHECK(json.find("\"passes\"") != std::string::npos && json.find("\"wave\"") != std::string::npos && json.find("light-cull") != std::string::npos);
}

JAGE_TEST(compile, reads_of_unwritten_transients_are_rejected) {
    auto dev = null_device();
    rg::Graph g(*dev);
    g.begin();
    r::TextureDesc td;
    td.width = td.height = 8;
    td.usage = r::TextureUsage::RenderTarget | r::TextureUsage::Sampled;
    const rg::TextureId t = g.create_texture(td);
    rg::PassDesc pd;
    pd.name = "reader";
    pd.reads = {rg::ResourceUse{t, rg::Access::ShaderRead}};
    pd.side_effects = true;
    (void)g.add_pass(std::move(pd));
    const std::uint64_t errors = jage::core::diagnostic_counts().error;
    JAGE_CHECK(!g.compile());
    JAGE_CHECK(jage::core::diagnostic_counts().error == errors + 1);
}

// A pass that loads what the pass before it left undefined is counted; the same pass over a stored target, or one that clears, is not.
JAGE_TEST(compile, a_load_after_a_dropped_store_is_counted) {
    const auto dev = null_device();
    for (const auto& [store, load, expected] : {std::tuple{r::StoreOp::DontCare, r::LoadOp::Load, 1u}, std::tuple{r::StoreOp::Store, r::LoadOp::Load, 0u}, std::tuple{r::StoreOp::DontCare, r::LoadOp::Clear, 0u}}) {
        rg::Graph g(*dev);
        g.begin();
        r::TextureDesc td;
        td.width = td.height = 4;
        td.format = r::Format::RGBA8Unorm;
        td.usage = r::TextureUsage::RenderTarget;
        td.name = "target";
        const rg::TextureId target = g.create_texture(td);
        for (const bool second : {false, true}) {
            rg::PassDesc p;
            p.name = second ? "second" : "first";
            rg::PassAttachment a;
            a.texture = target;
            a.load = second ? load : r::LoadOp::Clear;
            a.store = second ? r::StoreOp::Store : store;
            p.colors = {a};
            p.side_effects = true;
            p.execute = [](rg::PassContext&) {};
            (void)g.add_pass(std::move(p));
        }
        JAGE_CHECK(g.compile() && g.frame_data().dropped_loads == expected);
        g.release();
    }
}

// a pass that samples a colour attachment, its resolve target or a depth it writes is a feedback loop; a read-only depth and another mip are not
JAGE_TEST(compile, a_pass_that_reads_what_it_renders_into_is_rejected) {
    auto dev = null_device();
    rg::Graph g(*dev);
    enum class Case { Color, Resolve, Depth, AllMips, ReadOnlyDepth, OtherMip };
    const auto compiles = [&](Case c) {
        g.begin();
        r::TextureDesc cd;
        cd.width = cd.height = 8;
        cd.mips = 2;
        cd.usage = r::TextureUsage::RenderTarget | r::TextureUsage::Sampled;
        cd.name = "feedback-color";
        const rg::TextureId color = g.create_texture(cd);
        r::TextureDesc md = cd;
        md.mips = 1;
        md.samples = 4;
        md.usage = r::TextureUsage::RenderTarget;
        md.name = "feedback-msaa";
        const rg::TextureId msaa = g.create_texture(md);
        r::TextureDesc dd = cd;
        dd.mips = 1;
        dd.format = r::Format::D32Float;
        dd.usage = r::TextureUsage::DepthStencil | r::TextureUsage::Sampled;
        dd.name = "feedback-depth";
        const rg::TextureId depth = g.create_texture(dd);
        rg::PassDesc w;
        w.name = "writer";
        rg::PassAttachment wa;
        wa.texture = color;
        w.colors = {wa};
        w.depth.texture = depth;
        (void)g.add_pass(std::move(w));
        rg::PassDesc pd;
        pd.name = "reader";
        pd.side_effects = true;
        rg::PassAttachment a;
        a.texture = color;
        a.mip = 1;
        if (c == Case::Resolve) { a.texture = msaa; a.resolve = color; a.mip = 0; }
        if (c == Case::Depth || c == Case::ReadOnlyDepth) { pd.depth.texture = depth; pd.depth.read_only = c == Case::ReadOnlyDepth; pd.depth.load = r::LoadOp::Load; }
        else pd.colors = {a};
        const rg::TextureId read = c == Case::Depth || c == Case::ReadOnlyDepth ? depth : color;
        const r::TextureRange range = c == Case::Color || c == Case::OtherMip ? r::TextureRange{0, 1, 0, 1} : r::TextureRange{};
        if (c == Case::Color) pd.colors[0].mip = 0;
        pd.reads = {rg::ResourceUse{read, rg::Access::ShaderRead, range}};
        (void)g.add_pass(std::move(pd));
        const std::uint64_t errors = jage::core::diagnostic_counts().error;
        const bool ok = g.compile();
        JAGE_CHECK(jage::core::diagnostic_counts().error == errors + (ok ? 0u : 1u));
        return ok;
    };
    JAGE_CHECK(!compiles(Case::Color));
    JAGE_CHECK(!compiles(Case::Resolve));
    JAGE_CHECK(!compiles(Case::Depth));
    JAGE_CHECK(!compiles(Case::AllMips));
    JAGE_CHECK(compiles(Case::ReadOnlyDepth));
    JAGE_CHECK(compiles(Case::OtherMip));
}

JAGE_TEST(execute, records_in_parallel_and_matches_the_reference) {
    jage::jobs::start();
    r::DeviceDesc dd;
    dd.validation = true;
    std::unique_ptr<r::Device> dev = r::create_device(dd);
    JAGE_CHECK(dev != nullptr);
    if (dev == nullptr) { jage::jobs::stop(); return; }
    const rg::TestGraphResult res = rg::run_test_graph(*dev, true);
    if (!res.compiled) std::printf("    %s\n", res.error.c_str());
    JAGE_CHECK(res.compiled);
    JAGE_CHECK(dev->frame_stats().command_lists >= 5);  // five surviving passes plus the readback list
    if (dev->capabilities().backend == r::Backend::Null) { std::printf("    null backend: no image comparison\n"); jage::jobs::stop(); return; }
    std::string dir;
    JAGE_CHECK(p::get_env("JAGE_GRAPH_REFERENCE_DIR", dir));
    std::vector<std::uint8_t> ref;
    const std::string ref_file = p::join(dir, "graph.rgba");
    if (jage::test::load_reference(ref_file, res.image, ref, dev->capabilities().backend == r::Backend::Metal)) {
        const std::size_t diff = r::compare_reference(res.image, ref, 1);
        if (diff != 0) { std::printf("    %zu bytes differ\n", diff); jage::test::keep_actual(ref_file, res.image); }
        JAGE_CHECK(diff == 0);
    }
    // the second frame reports the GPU times of the first
    bool timed = false;
    for (const rg::PassStats& ps : res.data.passes) if (!ps.culled && ps.gpu_ns > 0) timed = true;
    JAGE_CHECK(timed || !dev->capabilities().timestamps);
    jage::jobs::stop();
}

// Bug: the graph kept the values of its first 64 batches only; 100 passes alternating between the graphics and the copy queue, each
// reading the last one's buffer, are 100 batches, and each after the first waits for the value the batch before it was submitted with.
JAGE_TEST(execute, every_batch_waits_for_the_value_of_the_batch_it_reads) {
    WaitRecorder dev;
    constexpr std::uint32_t kPasses = 100;
    std::vector<r::BufferHandle> handles;
    r::BufferDesc bd;
    bd.size = 16;
    bd.usage = r::BufferUsage::Storage | r::BufferUsage::CopySource | r::BufferUsage::CopyDest;
    for (std::uint32_t i = 0; i <= kPasses; ++i) handles.push_back(dev.create_buffer(bd, {}));
    rg::Graph g(dev);
    g.begin();
    std::vector<rg::BufferId> ids;
    for (const r::BufferHandle h : handles) ids.push_back(g.import_buffer(h, r::ResourceState::Common));
    std::vector<std::string> names;
    for (std::uint32_t i = 0; i < kPasses; ++i) names.push_back("pass-" + std::to_string(i));
    for (std::uint32_t i = 0; i < kPasses; ++i) {
        rg::PassDesc pd;
        pd.name = names[i];
        const bool copy = i % 2 == 1;
        pd.queue = copy ? r::QueueType::Copy : r::QueueType::Graphics;
        if (i > 0) pd.reads = {rg::ResourceUse{ids[i], copy ? rg::Access::CopySource : rg::Access::ShaderRead}};
        pd.writes = {rg::ResourceUse{ids[i + 1], copy ? rg::Access::CopyDest : rg::Access::ShaderWrite}};
        pd.side_effects = true;
        (void)g.add_pass(std::move(pd));
    }
    JAGE_CHECK(g.compile());
    g.execute();
    JAGE_CHECK(g.frame_data().batches.size() == kPasses && dev.submits.size() == kPasses && dev.waits.size() == kPasses - 1);
    std::uint32_t right = 0;
    for (const WaitRecorder::Wait& w : dev.waits) {
        if (w.before == 0 || w.before > dev.submits.size()) continue;
        const WaitRecorder::Submit& input = dev.submits[w.before - 1];
        if (w.on == input.queue && w.value == input.value) ++right;
    }
    std::printf("    %zu batches, %u of %zu waits for the value of the batch they read\n", g.frame_data().batches.size(), right, dev.waits.size());
    JAGE_CHECK(right == kPasses - 1);
    for (const r::BufferHandle h : handles) dev.destroy(h);
}

// A target the copy queue reads and a later graphics pass then reads as a shader resource: the graphics batch, which moves the target out of
// Common, waits for the copy batch, or it changes the state under a running copy (D3D12 debug layer ids 1047 and 1425).
JAGE_TEST(execute, a_batch_that_moves_a_target_after_a_copy_queue_read_waits_for_that_read) {
    WaitRecorder dev;
    r::BufferDesc bd;
    bd.size = r::texture_copy_pitch(8 * 4) * 8;
    bd.memory = r::MemoryKind::Readback;
    bd.usage = r::BufferUsage::CopyDest;
    const r::BufferHandle readback = dev.create_buffer(bd, {});
    rg::Graph g(dev);
    dev.begin_frame();
    g.begin();
    r::TextureDesc td;
    td.width = 8; td.height = 8;
    td.format = r::Format::RG16Float;
    td.usage = r::TextureUsage::RenderTarget | r::TextureUsage::Sampled | r::TextureUsage::CopySource;
    const rg::TextureId motion = g.create_texture(td);
    const rg::TextureId shown = g.create_texture(td);
    rg::PassDesc draw;
    draw.name = "draw";
    rg::PassAttachment a;
    a.texture = motion;
    a.load = r::LoadOp::Clear;
    a.store = r::StoreOp::Store;
    draw.colors = {a};
    draw.execute = [](rg::PassContext&) {};
    (void)g.add_pass(std::move(draw));
    rg::PassDesc copy;
    copy.name = "readback";
    copy.queue = r::QueueType::Copy;
    copy.reads = {rg::ResourceUse{motion, rg::Access::CopySource}};
    copy.side_effects = true;
    copy.execute = [motion, readback](rg::PassContext& ctx) { ctx.list.copy_texture_to_buffer(ctx.texture(motion), r::TextureRegion{}, readback, 0, r::texture_copy_pitch(8 * 4)); };
    (void)g.add_pass(std::move(copy));
    rg::PassDesc view;
    view.name = "view";
    view.reads = {rg::ResourceUse{motion, rg::Access::ShaderRead}};
    rg::PassAttachment v;
    v.texture = shown;
    v.load = r::LoadOp::Clear;
    v.store = r::StoreOp::Store;
    view.colors = {v};
    view.side_effects = true;
    view.execute = [](rg::PassContext&) {};
    (void)g.add_pass(std::move(view));
    JAGE_CHECK(g.compile());
    g.execute();
    dev.end_frame();
    const rg::FrameData& d = g.frame_data();
    // the view's batch is the third submit; a wait recorded before it on the copy queue's value of the second
    bool waited = false;
    for (const WaitRecorder::Wait& w : dev.waits) if (dev.submits.size() == 3 && w.before == 2 && w.on == r::QueueType::Copy && w.value == dev.submits[1].value) waited = true;
    std::printf("    %zu submits (%s, %s, %s), %zu waits, the view waits for the copy: %d\n", dev.submits.size(), pass(d, "draw").queue == r::QueueType::Graphics ? "graphics" : "other",
                pass(d, "readback").queue == r::QueueType::Copy ? "copy" : "other", pass(d, "view").queue == r::QueueType::Graphics ? "graphics" : "other", dev.waits.size(), waited ? 1 : 0);
    JAGE_CHECK(pass(d, "readback").queue == r::QueueType::Copy && pass(d, "view").batch == 2);
    JAGE_CHECK(waited);
    g.release();
    dev.destroy(readback);
}

// Frame N reads a transient on the copy queue; frame N+1 draws into the same physical target on the graphics queue while that read is still in
// flight: the draw's batch waits for exactly the copy queue's value of frame N. Two frames without a copy read add no wait.
JAGE_TEST(execute, a_frame_that_moves_a_reused_target_waits_for_the_last_frames_copy_read_in_flight) {
    WaitRecorder dev;
    dev.completed_cap = 0;
    r::BufferDesc bd;
    bd.size = r::texture_copy_pitch(8 * 4) * 8;
    bd.memory = r::MemoryKind::Readback;
    bd.usage = r::BufferUsage::CopyDest;
    const r::BufferHandle readback = dev.create_buffer(bd, {});
    r::TextureDesc td;
    td.width = 8; td.height = 8;
    td.format = r::Format::RG16Float;
    td.usage = r::TextureUsage::RenderTarget | r::TextureUsage::Sampled | r::TextureUsage::CopySource;
    const auto frame = [&](rg::Graph& g, bool read) {
        dev.begin_frame();
        g.begin();
        const rg::TextureId motion = g.create_texture(td);
        rg::PassDesc draw;
        draw.name = "draw";
        rg::PassAttachment a;
        a.texture = motion;
        a.load = r::LoadOp::Clear;
        a.store = r::StoreOp::Store;
        draw.colors = {a};
        draw.side_effects = true;
        draw.execute = [](rg::PassContext&) {};
        (void)g.add_pass(std::move(draw));
        if (read) {
            rg::PassDesc copy;
            copy.name = "readback";
            copy.queue = r::QueueType::Copy;
            copy.reads = {rg::ResourceUse{motion, rg::Access::CopySource}};
            copy.side_effects = true;
            copy.execute = [motion, readback](rg::PassContext& ctx) { ctx.list.copy_texture_to_buffer(ctx.texture(motion), r::TextureRegion{}, readback, 0, r::texture_copy_pitch(8 * 4)); };
            (void)g.add_pass(std::move(copy));
        }
        JAGE_CHECK(g.compile());
        g.execute();
        dev.end_frame();
    };
    rg::Graph g(dev);
    frame(g, true);
    JAGE_CHECK(dev.submits.size() == 2 && dev.submits[1].queue == r::QueueType::Copy);
    const std::uint64_t copy_value = dev.submits.size() == 2 ? dev.submits[1].value : 0;
    const std::size_t waits_before = dev.waits.size();
    frame(g, false);
    std::size_t on_copy = 0, other = 0;
    for (std::size_t i = waits_before; i < dev.waits.size(); ++i) (dev.waits[i].on == r::QueueType::Copy && dev.waits[i].value == copy_value && dev.waits[i].before == 2 ? on_copy : other) += 1;
    rg::Graph plain(dev);
    const std::size_t plain_before = dev.waits.size();
    frame(plain, false);
    frame(plain, false);
    const std::size_t plain_waits = dev.waits.size() - plain_before;
    const bool shown = !g.frame_data().batches.empty() && g.frame_data().batches[0].waits_other_queue;
    rg::Graph done(dev);
    frame(done, true);
    dev.completed_cap = dev.submits.back().value;
    const std::size_t done_before = dev.waits.size();
    frame(done, false);
    const std::size_t done_waits = dev.waits.size() - done_before;
    std::printf("    the frame after the copy read: %zu waits for the copy value %llu, %zu others, shown as a wait %d; after a completed copy read: %zu waits; two frames without a copy read: %zu waits\n",
                on_copy, static_cast<unsigned long long>(copy_value), other, shown ? 1 : 0, done_waits, plain_waits);
    JAGE_CHECK(on_copy == 1 && other == 0 && shown);
    JAGE_CHECK(done_waits == 1 && dev.waits.back().on == r::QueueType::Copy && dev.waits.back().value == dev.completed_cap);
    JAGE_CHECK(plain_waits == 0);
    g.release();
    plain.release();
    done.release();
    dev.destroy(readback);
}

#if defined(JAGE_RHI_VULKAN)
JAGE_TEST(execute, a_completed_copy_returns_its_image_before_the_next_frame_draws) {
    if (jage::test::forced_gles_class() != r::DeviceClass::None) return;
    r::DeviceDesc dd;
    dd.backend = r::Backend::Vulkan;
    dd.prefer_native = false;
    dd.validation = true;
    auto device = r::create_device(dd);
    if (!device) { JAGE_CHECK(!jage::test::vulkan_required()); return; }
    r::VulkanDeviceReport report;
    JAGE_CHECK(r::vulkan_device_report(*device, report));
    if (!report.transfer) {
        device.reset();
        std::string prior;
        const bool had = jage::platform::get_env("JAGE_VULKAN_TRANSFER", prior);
        JAGE_CHECK(jage::platform::set_env("JAGE_VULKAN_TRANSFER", "simulate"));
        device = r::create_device(dd);
        JAGE_CHECK(had ? jage::platform::set_env("JAGE_VULKAN_TRANSFER", prior) : jage::platform::unset_env("JAGE_VULKAN_TRANSFER"));
        JAGE_CHECK(device && r::vulkan_device_report(*device, report) && report.transfer);
        if (!device) return;
    }
    auto& dev = *device;
    r::BufferDesc bd;
    bd.size = r::texture_copy_pitch(8 * 4) * 8;
    bd.memory = r::MemoryKind::Readback;
    bd.usage = r::BufferUsage::CopyDest;
    const r::BufferHandle readback = dev.create_buffer(bd, {});
    r::TextureDesc td;
    td.width = 8; td.height = 8;
    td.format = r::Format::RG16Float;
    td.usage = r::TextureUsage::RenderTarget | r::TextureUsage::Sampled | r::TextureUsage::CopySource;
    const auto frame = [&](rg::Graph& g, bool read) {
        dev.begin_frame();
        g.begin();
        const rg::TextureId motion = g.create_texture(td);
        rg::PassDesc draw;
        draw.name = "draw";
        rg::PassAttachment a;
        a.texture = motion;
        a.load = r::LoadOp::Clear;
        a.store = r::StoreOp::Store;
        draw.colors = {a};
        draw.side_effects = true;
        draw.execute = [](rg::PassContext&) {};
        (void)g.add_pass(std::move(draw));
        if (read) {
            rg::PassDesc copy;
            copy.name = "readback";
            copy.queue = r::QueueType::Copy;
            copy.reads = {rg::ResourceUse{motion, rg::Access::CopySource}};
            copy.side_effects = true;
            copy.execute = [motion, readback](rg::PassContext& ctx) { ctx.list.copy_texture_to_buffer(ctx.texture(motion), r::TextureRegion{}, readback, 0, r::texture_copy_pitch(8 * 4)); };
            (void)g.add_pass(std::move(copy));
        }
        JAGE_CHECK(g.compile());
        g.execute();
        dev.end_frame();
    };
    rg::Graph graph(dev);
    r::vulkan_faults::TransferTrace trace;
    r::vulkan_faults::trace_transfers(&trace);
    frame(graph, true);
    dev.wait_idle();
    JAGE_CHECK(pass(graph.frame_data(), "readback").queue == r::QueueType::Copy);
    JAGE_CHECK(trace.barriers.size() == 3 && trace.barriers.back().release);
    frame(graph, false);
    dev.wait_idle();
    r::vulkan_faults::trace_transfers(nullptr);
    JAGE_CHECK(trace.barriers.size() == 4);
    for (std::size_t i = 1; i < trace.barriers.size(); i += 2) {
        const auto& a = trace.barriers[i - 1];
        const auto& b = trace.barriers[i];
        JAGE_CHECK(a.release && !b.release && a.image == b.image && a.mip == b.mip && a.layer == b.layer && a.from == b.from && a.to == b.to);
    }
    JAGE_CHECK(r::vulkan_device_report(dev, report) && report.pending_ranges == 0 && report.validation_messages == 0);
    graph.release();
    dev.destroy(readback);
}
#endif

// A transient read last on the copy queue hands its physical target to a later transient of the same description: the graphics batch that
// draws the second waits for the copy queue's read of the first.
JAGE_TEST(execute, an_aliased_target_drawn_after_a_copy_queue_read_of_its_previous_occupant_waits_for_that_read) {
    WaitRecorder dev;
    dev.completed_cap = 0;
    r::BufferDesc bd;
    bd.size = r::texture_copy_pitch(8 * 4) * 8;
    bd.memory = r::MemoryKind::Readback;
    bd.usage = r::BufferUsage::CopyDest;
    const r::BufferHandle readback = dev.create_buffer(bd, {});
    r::TextureDesc td;
    td.width = 8; td.height = 8;
    td.format = r::Format::RG16Float;
    td.usage = r::TextureUsage::RenderTarget | r::TextureUsage::Sampled | r::TextureUsage::CopySource;
    rg::Graph g(dev);
    dev.begin_frame();
    g.begin();
    const rg::TextureId first = g.create_texture(td);
    const rg::TextureId second = g.create_texture(td);
    const auto draw_into = [&](const char* name, rg::TextureId t) {
        rg::PassDesc d;
        d.name = name;
        rg::PassAttachment a;
        a.texture = t;
        a.load = r::LoadOp::Clear;
        a.store = r::StoreOp::Store;
        d.colors = {a};
        d.side_effects = true;
        d.execute = [](rg::PassContext&) {};
        (void)g.add_pass(std::move(d));
    };
    draw_into("draw", first);
    rg::PassDesc copy;
    copy.name = "readback";
    copy.queue = r::QueueType::Copy;
    copy.reads = {rg::ResourceUse{first, rg::Access::CopySource}};
    copy.side_effects = true;
    copy.execute = [first, readback](rg::PassContext& ctx) { ctx.list.copy_texture_to_buffer(ctx.texture(first), r::TextureRegion{}, readback, 0, r::texture_copy_pitch(8 * 4)); };
    (void)g.add_pass(std::move(copy));
    draw_into("next", second);
    JAGE_CHECK(g.compile());
    g.execute();
    dev.end_frame();
    const rg::FrameData& d = g.frame_data();
    const bool aliased = d.resources.size() >= 2 && d.resources[first.index].physical == d.resources[second.index].physical;
    bool waited = false;
    for (const WaitRecorder::Wait& w : dev.waits) if (dev.submits.size() == 3 && w.before == 2 && w.on == r::QueueType::Copy && w.value == dev.submits[1].value) waited = true;
    std::printf("    %zu submits, one physical target for both %d, %zu waits, the second draw waits for the copy: %d\n", dev.submits.size(), aliased ? 1 : 0, dev.waits.size(), waited ? 1 : 0);
    JAGE_CHECK(aliased && pass(d, "next").batch == 2);
    JAGE_CHECK(waited);
    g.release();
    dev.destroy(readback);
}

// Passes in one batch that share a physical resource (including aliased transients) must record in order, while disjoint passes still overlap.
JAGE_TEST(execute, passes_sharing_a_physical_resource_record_in_order_while_independent_passes_record_in_parallel) {
    jage::jobs::ScopedStart pool(4);
    r::DeviceDesc dd;
    dd.validation = true;
    std::unique_ptr<r::Device> dev = r::create_device(dd);
    if (dev == nullptr) dev = null_device();
    JAGE_CHECK(dev != nullptr);
    if (dev == nullptr) return;
    rg::Graph g(*dev);
    g.begin();
    r::TextureDesc shared_desc;
    shared_desc.width = 320;
    shared_desc.height = 200;
    shared_desc.format = r::Format::RGBA16Float;
    shared_desc.usage = r::TextureUsage::RenderTarget | r::TextureUsage::Sampled;
    shared_desc.name = "t1";
    const rg::TextureId t1 = g.create_texture(shared_desc);
    r::TextureDesc indep_desc;
    indep_desc.width = 64;
    indep_desc.height = 64;
    indep_desc.format = r::Format::R32Float;
    indep_desc.usage = r::TextureUsage::RenderTarget | r::TextureUsage::Sampled;
    indep_desc.name = "t-indep";
    const rg::TextureId t_indep = g.create_texture(indep_desc);
    r::TextureDesc mid_desc;
    mid_desc.width = 320;
    mid_desc.height = 200;
    mid_desc.format = r::Format::RG16Float;
    mid_desc.usage = r::TextureUsage::RenderTarget | r::TextureUsage::Sampled;
    mid_desc.name = "t2";
    const rg::TextureId t2 = g.create_texture(mid_desc);
    shared_desc.name = "t3";
    const rg::TextureId t3 = g.create_texture(shared_desc);

    std::atomic<bool> a_entered{false}, a_done{false}, indep_done{false}, b_entered{false}, b_done{false}, c_entered{false};
    bool indep_overlapped_a = false, b_saw_a_done = false, c_saw_a_done = false, c_saw_b_done = false;
    {
        rg::PassDesc p;
        p.name = "pass-a";
        rg::PassAttachment a;
        a.texture = t1;
        a.load = r::LoadOp::Clear;
        a.clear[0] = a.clear[1] = a.clear[2] = 0.0f;
        a.clear[3] = 1.0f;
        p.colors = {a};
        p.execute = [&](rg::PassContext&) {
            a_entered.store(true, std::memory_order_release);
            const auto start = std::chrono::steady_clock::now();
            std::chrono::steady_clock::time_point indep_at{};
            bool saw_indep = false;
            while (std::chrono::steady_clock::now() - start < std::chrono::milliseconds(1500)) {
                if (b_entered.load(std::memory_order_acquire) || c_entered.load(std::memory_order_acquire)) break;
                const bool have_indep = jage::jobs::worker_count() < 2 || indep_done.load(std::memory_order_acquire);
                if (have_indep) {
                    if (!saw_indep) { saw_indep = true; indep_at = std::chrono::steady_clock::now(); }
                    if (std::chrono::steady_clock::now() - indep_at >= std::chrono::milliseconds(150)) break;
                }
                std::this_thread::yield();
            }
            a_done.store(true, std::memory_order_release);
        };
        (void)g.add_pass(std::move(p));
    }
    {
        rg::PassDesc p;
        p.name = "pass-indep";
        rg::PassAttachment a;
        a.texture = t_indep;
        a.load = r::LoadOp::Clear;
        a.clear[0] = a.clear[1] = a.clear[2] = a.clear[3] = 1.0f;
        p.colors = {a};
        p.execute = [&](rg::PassContext&) {
            if (jage::jobs::worker_count() >= 2) {
                const auto start = std::chrono::steady_clock::now();
                while (!a_entered.load(std::memory_order_acquire) && std::chrono::steady_clock::now() - start < std::chrono::milliseconds(1500)) std::this_thread::yield();
                indep_overlapped_a = a_entered.load(std::memory_order_acquire) && !a_done.load(std::memory_order_acquire);
            }
            indep_done.store(true, std::memory_order_release);
        };
        (void)g.add_pass(std::move(p));
    }
    {
        rg::PassDesc p;
        p.name = "pass-b";
        p.reads = {rg::ResourceUse{t1, rg::Access::ShaderRead}};
        rg::PassAttachment a;
        a.texture = t2;
        a.load = r::LoadOp::DontCare;
        p.colors = {a};
        p.execute = [&](rg::PassContext&) {
            b_saw_a_done = a_done.load(std::memory_order_acquire);
            b_entered.store(true, std::memory_order_release);
            b_done.store(true, std::memory_order_release);
        };
        (void)g.add_pass(std::move(p));
    }
    {
        rg::PassDesc p;
        p.name = "pass-c";
        p.reads = {rg::ResourceUse{t2, rg::Access::ShaderRead}, rg::ResourceUse{t_indep, rg::Access::ShaderRead}};
        rg::PassAttachment a;
        a.texture = t3;
        a.load = r::LoadOp::Clear;
        a.clear[0] = 0.214f;
        a.clear[1] = 0.319f;
        a.clear[2] = 0.448f;
        a.clear[3] = 1.0f;
        p.colors = {a};
        p.execute = [&](rg::PassContext&) {
            c_saw_a_done = a_done.load(std::memory_order_acquire);
            c_saw_b_done = b_done.load(std::memory_order_acquire);
            c_entered.store(true, std::memory_order_release);
        };
        (void)g.add_pass(std::move(p));
    }
    g.export_resource(t3, r::ResourceState::ShaderRead);
    JAGE_CHECK(g.compile());
    const rg::FrameData& d = g.frame_data();
    JAGE_CHECK(d.batches.size() == 1 && resource(d, "t3").physical == resource(d, "t1").physical);
    JAGE_CHECK(pass(d, "pass-a").wave == 0 && pass(d, "pass-indep").wave == 0 && pass(d, "pass-b").wave == 1 && pass(d, "pass-c").wave == 2);
    dev->begin_frame();
    g.execute();
    dev->end_frame();
    dev->wait_idle();
    g.release();
    std::printf("    aliased physical %u, indep_overlapped_a=%d, b_saw_a_done=%d, c_saw_a_done=%d, c_saw_b_done=%d\n",
                resource(d, "t1").physical, indep_overlapped_a ? 1 : 0, b_saw_a_done ? 1 : 0, c_saw_a_done ? 1 : 0, c_saw_b_done ? 1 : 0);
    JAGE_CHECK(b_saw_a_done);
    JAGE_CHECK(c_saw_a_done && c_saw_b_done);
    if (jage::jobs::worker_count() >= 2) JAGE_CHECK(indep_overlapped_a);
}

// Two non-mutating readers of a physical resource (wave 3 then wave 2) before an aliased clear must keep PhysicalWave::last_use at max(3, 2) = 3 so the clear records in wave 4.
JAGE_TEST(execute, lower_wave_reader_does_not_let_aliased_clear_overlap_higher_wave_reader) {
    jage::jobs::ScopedStart pool(4);
    r::DeviceDesc dd;
    dd.validation = true;
    std::unique_ptr<r::Device> dev = r::create_device(dd);
    if (dev == nullptr) dev = null_device();
    JAGE_CHECK(dev != nullptr);
    if (dev == nullptr) return;
    rg::Graph g(*dev);
    g.begin();
    r::TextureDesc shared_desc;
    shared_desc.width = 320;
    shared_desc.height = 200;
    shared_desc.format = r::Format::RGBA16Float;
    shared_desc.usage = r::TextureUsage::RenderTarget | r::TextureUsage::Sampled;
    shared_desc.name = "t1";
    const rg::TextureId t1 = g.create_texture(shared_desc);
    r::TextureDesc chain_desc;
    chain_desc.width = 64;
    chain_desc.height = 64;
    chain_desc.format = r::Format::R32Float;
    chain_desc.usage = r::TextureUsage::RenderTarget | r::TextureUsage::Sampled;
    chain_desc.name = "t-chain1";
    const rg::TextureId t_chain1 = g.create_texture(chain_desc);
    chain_desc.name = "t-chain2";
    const rg::TextureId t_chain2 = g.create_texture(chain_desc);
    r::TextureDesc out_hi_desc;
    out_hi_desc.width = 64;
    out_hi_desc.height = 64;
    out_hi_desc.format = r::Format::RGBA8Unorm;
    out_hi_desc.usage = r::TextureUsage::RenderTarget | r::TextureUsage::Sampled;
    out_hi_desc.name = "t-out-hi";
    const rg::TextureId t_out_hi = g.create_texture(out_hi_desc);
    r::TextureDesc out_lo_desc;
    out_lo_desc.width = 64;
    out_lo_desc.height = 64;
    out_lo_desc.format = r::Format::RG16Float;
    out_lo_desc.usage = r::TextureUsage::RenderTarget | r::TextureUsage::Sampled;
    out_lo_desc.name = "t-out-lo";
    const rg::TextureId t_out_lo = g.create_texture(out_lo_desc);
    shared_desc.name = "t3";
    const rg::TextureId t3 = g.create_texture(shared_desc);

    std::atomic<bool> hi_done{false}, clear_entered{false};
    bool clear_saw_hi_done = false;
    auto add_color = [](rg::PassDesc& p, rg::TextureId tex, r::LoadOp load = r::LoadOp::Clear) {
        rg::PassAttachment a;
        a.texture = tex;
        a.load = load;
        p.colors = {a};
    };
    {
        rg::PassDesc p;
        p.name = "p0-write-t1";
        add_color(p, t1);
        p.execute = [](rg::PassContext&) {};
        (void)g.add_pass(std::move(p));
    }
    {
        rg::PassDesc p;
        p.name = "p1-transition-t1";
        p.reads = {rg::ResourceUse{t1, rg::Access::ShaderRead}};
        add_color(p, t_chain1);
        p.execute = [](rg::PassContext&) {};
        (void)g.add_pass(std::move(p));
    }
    {
        rg::PassDesc p;
        p.name = "p2-chain";
        p.reads = {rg::ResourceUse{t_chain1, rg::Access::ShaderRead}};
        add_color(p, t_chain2);
        p.execute = [](rg::PassContext&) {};
        (void)g.add_pass(std::move(p));
    }
    {
        rg::PassDesc p;
        p.name = "p3-hi-reader";
        p.reads = {rg::ResourceUse{t_chain2, rg::Access::ShaderRead}, rg::ResourceUse{t1, rg::Access::ShaderRead}};
        add_color(p, t_out_hi);
        p.execute = [&](rg::PassContext&) {
            const auto start = std::chrono::steady_clock::now();
            while (std::chrono::steady_clock::now() - start < std::chrono::milliseconds(150)) {
                if (clear_entered.load(std::memory_order_acquire)) break;
                std::this_thread::yield();
            }
            hi_done.store(true, std::memory_order_release);
        };
        (void)g.add_pass(std::move(p));
    }
    {
        rg::PassDesc p;
        p.name = "p4-lo-reader";
        p.reads = {rg::ResourceUse{t1, rg::Access::ShaderRead}};
        add_color(p, t_out_lo);
        p.execute = [](rg::PassContext&) {};
        (void)g.add_pass(std::move(p));
    }
    {
        rg::PassDesc p;
        p.name = "p5-aliased-clear";
        p.reads = {rg::ResourceUse{t_out_lo, rg::Access::ShaderRead}};
        add_color(p, t3);
        p.execute = [&](rg::PassContext&) {
            clear_saw_hi_done = hi_done.load(std::memory_order_acquire);
            clear_entered.store(true, std::memory_order_release);
        };
        (void)g.add_pass(std::move(p));
    }
    g.export_resource(t_out_hi, r::ResourceState::ShaderRead);
    g.export_resource(t3, r::ResourceState::ShaderRead);
    JAGE_CHECK(g.compile());
    const rg::FrameData& d = g.frame_data();
    JAGE_CHECK(d.batches.size() == 1 && resource(d, "t3").physical == resource(d, "t1").physical &&
               resource(d, "t-out-hi").physical != resource(d, "t-out-lo").physical);
    JAGE_CHECK(pass(d, "p0-write-t1").wave == 0 && pass(d, "p1-transition-t1").wave == 1 && pass(d, "p2-chain").wave == 2 &&
               pass(d, "p3-hi-reader").wave == 3 && pass(d, "p4-lo-reader").wave == 2 && pass(d, "p5-aliased-clear").wave == 4);
    dev->begin_frame();
    g.execute();
    dev->end_frame();
    dev->wait_idle();
    g.release();
    std::printf("    multi-reader aliased physical %u, clear_saw_hi_done=%d\n",
                resource(d, "t1").physical, clear_saw_hi_done ? 1 : 0);
    JAGE_CHECK(clear_saw_hi_done);
}

// Disjoint dependency chains must overlap across wave depths rather than blocking behind a global wave barrier.
JAGE_TEST(execute, independent_chains_overlap_across_waves) {
    jage::jobs::ScopedStart pool(4);
    r::DeviceDesc dd;
    dd.validation = true;
    std::unique_ptr<r::Device> dev = r::create_device(dd);
    if (dev == nullptr) dev = null_device();
    JAGE_CHECK(dev != nullptr);
    if (dev == nullptr) return;
    rg::Graph g(*dev);
    g.begin();
    auto make_tex = [&](const char* name, r::Format fmt) {
        r::TextureDesc td;
        td.width = 64;
        td.height = 64;
        td.format = fmt;
        td.usage = r::TextureUsage::RenderTarget | r::TextureUsage::Sampled;
        td.name = name;
        return g.create_texture(td);
    };
    const rg::TextureId t_a0 = make_tex("t-a0", r::Format::RGBA16Float);
    const rg::TextureId t_a1 = make_tex("t-a1", r::Format::RG16Float);
    const rg::TextureId t_b0 = make_tex("t-b0", r::Format::R32Float);
    const rg::TextureId t_out = make_tex("t-out", r::Format::RGBA8Unorm);

    std::atomic<bool> a0_done{false}, a1_entered{false}, b0_done{false};
    bool a1_saw_a0_done = false, a1_overlapped_b0 = false;
    auto add_color = [](rg::PassDesc& p, rg::TextureId tex) {
        rg::PassAttachment a;
        a.texture = tex;
        a.load = r::LoadOp::Clear;
        p.colors = {a};
    };
    {
        rg::PassDesc p;
        p.name = "pass-a0";
        add_color(p, t_a0);
        p.execute = [&](rg::PassContext&) { a0_done.store(true, std::memory_order_release); };
        (void)g.add_pass(std::move(p));
    }
    {
        rg::PassDesc p;
        p.name = "pass-a1";
        p.reads = {rg::ResourceUse{t_a0, rg::Access::ShaderRead}};
        add_color(p, t_a1);
        p.execute = [&](rg::PassContext&) {
            a1_saw_a0_done = a0_done.load(std::memory_order_acquire);
            a1_entered.store(true, std::memory_order_release);
            if (jage::jobs::worker_count() >= 2) {
                const auto start = std::chrono::steady_clock::now();
                while (!b0_done.load(std::memory_order_acquire) && std::chrono::steady_clock::now() - start < std::chrono::milliseconds(1500)) std::this_thread::yield();
            }
        };
        (void)g.add_pass(std::move(p));
    }
    {
        rg::PassDesc p;
        p.name = "pass-b0";
        add_color(p, t_b0);
        p.execute = [&](rg::PassContext&) {
            if (jage::jobs::worker_count() >= 2) {
                const auto start = std::chrono::steady_clock::now();
                while (!a1_entered.load(std::memory_order_acquire) && std::chrono::steady_clock::now() - start < std::chrono::milliseconds(1500)) std::this_thread::yield();
                a1_overlapped_b0 = a1_entered.load(std::memory_order_acquire);
            }
            b0_done.store(true, std::memory_order_release);
        };
        (void)g.add_pass(std::move(p));
    }
    {
        rg::PassDesc p;
        p.name = "pass-join";
        p.reads = {rg::ResourceUse{t_a1, rg::Access::ShaderRead}, rg::ResourceUse{t_b0, rg::Access::ShaderRead}};
        add_color(p, t_out);
        p.execute = [](rg::PassContext&) {};
        (void)g.add_pass(std::move(p));
    }
    g.export_resource(t_out, r::ResourceState::ShaderRead);
    JAGE_CHECK(g.compile());
    const rg::FrameData& d = g.frame_data();
    const std::uint32_t p_a0 = resource(d, "t-a0").physical, p_a1 = resource(d, "t-a1").physical, p_b0 = resource(d, "t-b0").physical, p_out = resource(d, "t-out").physical;
    JAGE_CHECK(d.batches.size() == 1);
    JAGE_CHECK(p_a0 != p_a1 && p_a0 != p_b0 && p_a0 != p_out && p_a1 != p_b0 && p_a1 != p_out && p_b0 != p_out);
    JAGE_CHECK(pass(d, "pass-a0").wave == 0 && pass(d, "pass-a1").wave == 1 && pass(d, "pass-b0").wave == 0 && pass(d, "pass-join").wave == 2);
    dev->begin_frame();
    g.execute();
    dev->end_frame();
    dev->wait_idle();
    g.release();
    std::printf("    a1_saw_a0_done=%d, a1_overlapped_b0=%d\n", a1_saw_a0_done ? 1 : 0, a1_overlapped_b0 ? 1 : 0);
    JAGE_CHECK(a1_saw_a0_done);
    if (jage::jobs::worker_count() >= 2) JAGE_CHECK(a1_overlapped_b0);
}

// Two readers of an imported read-only buffer whose first pass transitions Common -> IndirectArgument still record in parallel.
JAGE_TEST(execute, readonly_buffer_readers_with_initial_transition_record_in_parallel) {
    jage::jobs::ScopedStart pool(4);
    r::DeviceDesc dd;
    dd.validation = true;
    std::unique_ptr<r::Device> dev = r::create_device(dd);
    if (dev == nullptr) dev = null_device();
    JAGE_CHECK(dev != nullptr);
    if (dev == nullptr) return;
    r::BufferDesc bd;
    bd.size = 256;
    bd.usage = r::BufferUsage::Indirect | r::BufferUsage::Storage;
    bd.memory = r::MemoryKind::Upload;
    bd.name = "indirect-readonly";
    const std::vector<std::uint8_t> zeros(256, 0);
    const r::BufferHandle buf = dev->create_buffer(bd, zeros);
    JAGE_CHECK(buf.valid());
    if (!buf.valid()) return;
    rg::Graph g(*dev);
    g.begin();
    const rg::BufferId buf_id = g.import_buffer(buf, r::ResourceState::Common, "indirect-readonly");
    auto make_tex = [&](const char* name, r::Format fmt) {
        r::TextureDesc td;
        td.width = 64;
        td.height = 64;
        td.format = fmt;
        td.usage = r::TextureUsage::RenderTarget | r::TextureUsage::Sampled;
        td.name = name;
        return g.create_texture(td);
    };
    const rg::TextureId t_r1 = make_tex("t-r1", r::Format::RGBA16Float);
    const rg::TextureId t_r2 = make_tex("t-r2", r::Format::RG16Float);
    const rg::TextureId t_out = make_tex("t-out-ro", r::Format::RGBA8Unorm);

    std::atomic<bool> r1_done{false}, r2_entered{false};
    bool r2_overlapped_r1 = false;
    auto add_color = [](rg::PassDesc& p, rg::TextureId tex) {
        rg::PassAttachment a;
        a.texture = tex;
        a.load = r::LoadOp::Clear;
        p.colors = {a};
    };
    {
        rg::PassDesc p;
        p.name = "pass-r1";
        p.reads = {rg::ResourceUse{buf_id, rg::Access::IndirectArgument}};
        add_color(p, t_r1);
        p.execute = [&](rg::PassContext&) {
            if (jage::jobs::worker_count() >= 2) {
                const auto start = std::chrono::steady_clock::now();
                while (!r2_entered.load(std::memory_order_acquire) && std::chrono::steady_clock::now() - start < std::chrono::milliseconds(1500)) std::this_thread::yield();
                r2_overlapped_r1 = r2_entered.load(std::memory_order_acquire);
            }
            r1_done.store(true, std::memory_order_release);
        };
        (void)g.add_pass(std::move(p));
    }
    {
        rg::PassDesc p;
        p.name = "pass-r2";
        p.reads = {rg::ResourceUse{buf_id, rg::Access::IndirectArgument}};
        add_color(p, t_r2);
        p.execute = [&](rg::PassContext&) {
            r2_entered.store(true, std::memory_order_release);
            if (jage::jobs::worker_count() >= 2) {
                const auto start = std::chrono::steady_clock::now();
                while (!r1_done.load(std::memory_order_acquire) && std::chrono::steady_clock::now() - start < std::chrono::milliseconds(1500)) std::this_thread::yield();
            }
        };
        (void)g.add_pass(std::move(p));
    }
    {
        rg::PassDesc p;
        p.name = "pass-join";
        p.reads = {rg::ResourceUse{t_r1, rg::Access::ShaderRead}, rg::ResourceUse{t_r2, rg::Access::ShaderRead}};
        add_color(p, t_out);
        p.execute = [](rg::PassContext&) {};
        (void)g.add_pass(std::move(p));
    }
    g.export_resource(t_out, r::ResourceState::ShaderRead);
    JAGE_CHECK(g.compile());
    const rg::FrameData& d = g.frame_data();
    const std::uint32_t p_r1 = resource(d, "t-r1").physical, p_r2 = resource(d, "t-r2").physical, p_out = resource(d, "t-out-ro").physical;
    JAGE_CHECK(d.batches.size() == 1);
    JAGE_CHECK(p_r1 != p_r2 && p_r1 != p_out && p_r2 != p_out);
    JAGE_CHECK(pass(d, "pass-r1").wave == 0 && pass(d, "pass-r2").wave == 0 && pass(d, "pass-join").wave == 1);
    dev->begin_frame();
    g.execute();
    dev->end_frame();
    dev->wait_idle();
    g.release();
    dev->destroy(buf);
    std::printf("    r1_wave=%u, r2_wave=%u, r2_overlapped_r1=%d\n", pass(d, "pass-r1").wave, pass(d, "pass-r2").wave, r2_overlapped_r1 ? 1 : 0);
    if (jage::jobs::worker_count() >= 2) JAGE_CHECK(r2_overlapped_r1);
}

// The calling thread records the longest chain: the deepest root first, then the deeper of two ready successors.
JAGE_TEST(execute, the_calling_thread_records_the_longest_chain) {
    jage::jobs::ScopedStart pool(4);
    r::DeviceDesc dd;
    dd.validation = true;
    std::unique_ptr<r::Device> dev = r::create_device(dd);
    if (dev == nullptr) dev = null_device();
    JAGE_CHECK(dev != nullptr);
    if (dev == nullptr) return;
    rg::Graph g(*dev);
    g.begin();
    auto make_tex = [&](const char* name, std::uint32_t width, r::Format format = r::Format::RGBA8Unorm) {
        r::TextureDesc td;
        td.width = width;
        td.height = 64;
        td.format = format;
        td.usage = r::TextureUsage::RenderTarget | r::TextureUsage::Sampled;
        td.name = name;
        return g.create_texture(td);
    };
    const rg::TextureId t_tiny = make_tex("t-tiny", 16), t_head = make_tex("t-head", 24), t_head2 = make_tex("t-head2", 24, r::Format::R32Float);
    const rg::TextureId t_short = make_tex("t-short", 32);
    const rg::TextureId t_long = make_tex("t-long", 40), t_long2 = make_tex("t-long2", 48), t_out = make_tex("t-out-chain", 56);
    const std::thread::id caller = std::this_thread::get_id();
    std::atomic<bool> head_entered{false};
    std::map<std::string, std::thread::id> recorded_on;
    std::mutex recorded_mutex;
    auto note = [&](const char* name) {
        const std::lock_guard lock(recorded_mutex);
        recorded_on[name] = std::this_thread::get_id();
    };
    auto add = [&](const char* name, std::vector<rg::TextureId> reads, std::vector<rg::TextureId> colors, std::function<void()> body) {
        rg::PassDesc p;
        p.name = name;
        for (const rg::TextureId t : reads) p.reads.push_back(rg::ResourceUse{t, rg::Access::ShaderRead});
        for (const rg::TextureId t : colors) {
            rg::PassAttachment a;
            a.texture = t;
            a.load = r::LoadOp::Clear;
            p.colors.push_back(a);
        }
        p.execute = [&note, name, body = std::move(body)](rg::PassContext&) {
            note(name);
            if (body) body();
        };
        (void)g.add_pass(std::move(p));
    };
    // declared first and a root of its own, so declaration order alone would run it on the calling thread
    add("pass-tiny", {}, {t_tiny}, [&] {
        if (jage::jobs::worker_count() < 2) return;
        const auto start = std::chrono::steady_clock::now();
        while (!head_entered.load(std::memory_order_acquire) && std::chrono::steady_clock::now() - start < std::chrono::milliseconds(1500)) std::this_thread::yield();
    });
    add("pass-head", {}, {t_head, t_head2}, [&] { head_entered.store(true, std::memory_order_release); });
    // each successor reads its own attachment of the head, so neither carries a barrier the other waits for
    add("pass-short", {t_head}, {t_short}, nullptr);
    add("pass-long", {t_head2}, {t_long}, nullptr);
    add("pass-long2", {t_long}, {t_long2}, nullptr);
    add("pass-join", {t_tiny, t_short, t_long2}, {t_out}, nullptr);
    g.export_resource(t_out, r::ResourceState::ShaderRead);
    JAGE_CHECK(g.compile());
    const rg::FrameData& d = g.frame_data();
    JAGE_CHECK(d.batches.size() == 1);
    std::vector<std::uint32_t> physical;
    for (const char* n : {"t-tiny", "t-head", "t-head2", "t-short", "t-long", "t-long2", "t-out-chain"}) physical.push_back(resource(d, n).physical);
    std::sort(physical.begin(), physical.end());
    JAGE_CHECK(std::adjacent_find(physical.begin(), physical.end()) == physical.end());
    JAGE_CHECK(pass(d, "pass-tiny").wave == 0 && pass(d, "pass-head").wave == 0 && pass(d, "pass-short").wave == 1 && pass(d, "pass-long").wave == 1 &&
               pass(d, "pass-long2").wave == 2 && pass(d, "pass-join").wave == 3);
    dev->begin_frame();
    g.execute();
    dev->end_frame();
    dev->wait_idle();
    g.release();
    JAGE_CHECK(recorded_on.size() == 6);
    const bool head_on_caller = recorded_on["pass-head"] == caller, long_on_caller = recorded_on["pass-long"] == caller, long2_on_caller = recorded_on["pass-long2"] == caller;
    std::printf("    on the calling thread: head=%d, long=%d, long2=%d, tiny=%d, short=%d\n", head_on_caller ? 1 : 0, long_on_caller ? 1 : 0, long2_on_caller ? 1 : 0,
                recorded_on["pass-tiny"] == caller ? 1 : 0, recorded_on["pass-short"] == caller ? 1 : 0);
    if (jage::jobs::worker_count() >= 2) JAGE_CHECK(head_on_caller && long_on_caller && long2_on_caller);
}

namespace {
// The three-pass mip chain: a copy fills mip 0, two compute passes each read one mip and write the next; the texture is exported readable.
struct ChainShader {
    jage::shaders::CompileResult result;
    std::vector<r::ShaderBinding> bindings;
    std::unique_ptr<r::ShaderObject> object;
    r::PipelineHandle pipeline;
    std::uint32_t src = 0, dst = 0;
};
bool chain_shader(r::Device& dev, ChainShader& out) {
    const std::string lib = p::join(jage::shaders::engine_library_path(), "rhi");
    jage::shaders::CompileRequest req;
    req.source_path = p::join(lib, "storage_mip.slang");
    req.search_paths.push_back(lib);
    req.entry = "csDown";
    req.stage = jage::shaders::Stage::Compute;
    req.target = r::shader_target(dev);
    out.result = jage::shaders::compile(req);
    if (!out.result.ok) { std::printf("    storage_mip.slang: %s\n", out.result.diagnostics.c_str()); return false; }
    for (const jage::shaders::Binding& b : out.result.bindings) {
        const r::BindingKind kind = b.kind == jage::shaders::BindingKind::Texture ? r::BindingKind::Texture : b.kind == jage::shaders::BindingKind::StorageTexture ? r::BindingKind::StorageTexture : b.kind == jage::shaders::BindingKind::PushConstant ? r::BindingKind::PushConstants : r::BindingKind::ConstantBuffer;
        out.bindings.push_back(r::ShaderBinding{b.name, kind, b.set, b.slot, b.size, b.writable, b.texture});
        if (b.name == "gSrc") out.src = b.slot;
        if (b.name == "gDst") out.dst = b.slot;
    }
    r::ShaderDesc sd;
    sd.stage = r::ShaderStage::Compute;
    sd.code = out.result.code;
    sd.entry = "csDown";
    sd.bindings = out.bindings;
    for (int i = 0; i < 3; ++i) sd.threadgroup[i] = out.result.threadgroup.size() == 3 ? out.result.threadgroup[static_cast<std::size_t>(i)] : 1u;
    sd.code_hash = out.result.key;
    sd.name = "storage_mip.slang";
    out.object = dev.create_shader(sd);
    if (out.object == nullptr) return false;
    r::ComputePipelineDesc cd;
    cd.compute = out.object.get();
    cd.name = "graph-mip-chain";
    out.pipeline = dev.create_compute_pipeline(cd);
    return out.pipeline.valid();
}
// Builds the chain on `g` over an imported 8 x 8 RGBA32Float texture of four mips; `shader` null records no dispatch (the null device).
rg::TextureId mip_chain(rg::Graph& g, r::TextureHandle tex, r::BufferHandle upload, const ChainShader* shader) {
    const rg::TextureId t = g.import_texture(tex, r::ResourceState::Common, "chain");
    const rg::BufferId src = g.import_buffer(upload, r::ResourceState::Common, "chain-upload");
    rg::PassDesc fill;
    fill.name = "chain-fill";
    fill.reads = {{src, rg::Access::CopySource}};
    fill.writes = {{t, rg::Access::CopyDest, r::TextureRange{0, 1}}};
    fill.execute = [](rg::PassContext&) {};
    fill.prologue = [t, src](rg::PassContext& ctx) {  // copies record outside the pass's compute pass
        r::TextureRegion region;
        region.width = region.height = 8;
        ctx.list.copy_buffer_to_texture(ctx.buffer(src), 0, r::texture_copy_pitch(8 * 16), ctx.texture(t), region);
    };
    (void)g.add_pass(std::move(fill));
    for (std::uint32_t m = 1; m <= 2; ++m) {
        rg::PassDesc down;
        down.name = m == 1 ? "chain-mip1" : "chain-mip2";
        down.queue = r::QueueType::Compute;
        down.reads = {{t, rg::Access::ShaderRead, r::TextureRange{m - 1, 1}}};
        down.writes = {{t, rg::Access::ShaderWrite, r::TextureRange{m, 1}}};
        down.execute = [t, m, shader](rg::PassContext& ctx) {
            if (shader == nullptr) return;
            ctx.list.set_pipeline(shader->pipeline);
            const std::uint32_t pc[4] = {8u >> m, 8u >> m, 0, 0};
            ctx.list.push_constants(std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t*>(pc), sizeof pc));
            ctx.list.set_parameter_texture(r::BindingKind::Texture, shader->src, ctx.texture(t), r::TextureRange{m - 1, 1});
            ctx.list.set_parameter_texture(r::BindingKind::StorageTexture, shader->dst, ctx.texture(t), r::TextureRange{m, 1});
            ctx.list.dispatch(1, 1, 1);
        };
        (void)g.add_pass(std::move(down));
    }
    g.export_resource(t, r::ResourceState::ShaderRead);
    return t;
}
}  // namespace

// The graph derives one state per mip: each pass moves only the mips it declares, and the export moves what is left (mip 2 written, mip 3 untouched).
JAGE_TEST(compile, storage_writes_of_one_mip_each_are_ordered_and_moved_per_mip) {
    std::unique_ptr<r::Device> dev = null_device();
    JAGE_CHECK(dev != nullptr);
    if (dev == nullptr) return;
    r::TextureDesc td;
    td.format = r::Format::RGBA32Float;
    td.width = td.height = 8;
    td.mips = 4;
    td.usage = r::TextureUsage::Sampled | r::TextureUsage::Storage | r::TextureUsage::CopyDest;
    const r::TextureHandle tex = dev->create_texture(td);
    r::BufferDesc bd;
    bd.size = r::texture_copy_pitch(8 * 16) * 8;
    bd.usage = r::BufferUsage::CopySource;
    bd.memory = r::MemoryKind::Upload;
    const r::BufferHandle upload = dev->create_buffer(bd);
    jage::jobs::start();
    rg::Graph g(*dev);
    g.begin();
    const rg::TextureId t = mip_chain(g, tex, upload, nullptr);
    JAGE_CHECK(g.compile());
    const rg::FrameData& d = g.frame_data();
    // fill: buffer, mip 0 to CopyDest and to ShaderRead (hoisted); mip1: mip 1 to ShaderWrite; mip2 on the graphics queue (no hoist before mip1):
    // mip 1 to ShaderRead, mip 2 to ShaderWrite, the export's mips 2 and 3 to ShaderRead (manual 09)
    JAGE_CHECK(pass(d, "chain-fill").barriers == 3 && pass(d, "chain-mip1").barriers == 1 && pass(d, "chain-mip2").barriers == 4);
    JAGE_CHECK(pass(d, "chain-mip1").queue == r::QueueType::Compute && pass(d, "chain-mip2").queue == r::QueueType::Graphics);
    JAGE_CHECK(pass(d, "chain-fill").batch < pass(d, "chain-mip1").batch && pass(d, "chain-mip1").batch < pass(d, "chain-mip2").batch);
    g.execute();
    JAGE_CHECK(g.final_state(t) == r::ResourceState::ShaderRead);
    std::printf("    barriers %u: fill %u, mip1 %u, mip2 %u\n", d.barrier_count, pass(d, "chain-fill").barriers, pass(d, "chain-mip1").barriers, pass(d, "chain-mip2").barriers);
    // a range past the texture's mips fails the compile, named
    g.begin();
    const rg::TextureId bad = g.import_texture(tex, r::ResourceState::ShaderRead, "chain");
    rg::PassDesc past;
    past.name = "past-the-mips";
    past.side_effects = true;
    past.writes = {{bad, rg::Access::ShaderWrite, r::TextureRange{4, 1}}};
    past.execute = [](rg::PassContext&) {};
    (void)g.add_pass(std::move(past));
    const std::uint64_t errors = jage::core::diagnostic_counts().error;
    JAGE_CHECK(!g.compile() && jage::core::diagnostic_counts().error == errors + 1);
    g.release();
    dev->destroy(tex);
    dev->destroy(upload);
    jage::jobs::stop();
}

// A pass that renders into mip 1 while its fragment stage writes mip 0 leaves mip 0 in ShaderWrite; the attachment moves only its own mip.
JAGE_TEST(compile, an_attachment_moves_only_its_mip_beside_a_storage_write_of_another) {
    std::unique_ptr<r::Device> dev = null_device();
    JAGE_CHECK(dev != nullptr);
    if (dev == nullptr) return;
    r::TextureDesc td;
    td.format = r::Format::RGBA16Float;
    td.width = td.height = 8;
    td.mips = 2;
    td.usage = r::TextureUsage::Sampled | r::TextureUsage::Storage | r::TextureUsage::RenderTarget;
    const r::TextureHandle tex = dev->create_texture(td);
    jage::jobs::start();
    rg::Graph g(*dev);
    g.begin();
    const rg::TextureId t = g.import_texture(tex, r::ResourceState::Common, "both");
    rg::PassDesc p;
    p.name = "draw-and-store";
    p.side_effects = true;
    rg::PassAttachment a;
    a.texture = t;
    a.mip = 1;
    p.colors = {a};
    p.writes = {{t, rg::Access::ShaderWrite, r::TextureRange{0, 1}}};
    p.execute = [t](rg::PassContext& ctx) { ctx.list.set_parameter_texture(r::BindingKind::StorageTexture, 0, ctx.texture(t), r::TextureRange{0, 1}); };
    (void)g.add_pass(std::move(p));
    g.export_resource(t, r::ResourceState::ShaderRead);
    const std::uint64_t errors = jage::core::diagnostic_counts().error;
    JAGE_CHECK(g.compile());
    g.execute();
    std::printf("    errors while the pass draws into mip 1 and binds mip 0: %llu\n", static_cast<unsigned long long>(jage::core::diagnostic_counts().error - errors));
    JAGE_CHECK(jage::core::diagnostic_counts().error == errors);
    g.release();
    dev->destroy(tex);
    jage::jobs::stop();
}

// A clear of mip 0 does not cull the pass that wrote mip 1 of an exported texture.
JAGE_TEST(compile, a_clear_of_one_mip_keeps_the_writer_of_another) {
    std::unique_ptr<r::Device> dev = null_device();
    JAGE_CHECK(dev != nullptr);
    if (dev == nullptr) return;
    r::TextureDesc td;
    td.format = r::Format::RGBA16Float;
    td.width = td.height = 8;
    td.mips = 2;
    td.usage = r::TextureUsage::Sampled | r::TextureUsage::Storage | r::TextureUsage::RenderTarget;
    const r::TextureHandle tex = dev->create_texture(td);
    jage::jobs::start();
    rg::Graph g(*dev);
    g.begin();
    const rg::TextureId t = g.import_texture(tex, r::ResourceState::Common, "two-mips");
    rg::PassDesc writer;
    writer.name = "write-mip1";
    writer.writes = {{t, rg::Access::ShaderWrite, r::TextureRange{1, 1}}};
    writer.execute = [](rg::PassContext&) {};
    (void)g.add_pass(std::move(writer));
    rg::PassDesc clear;
    clear.name = "clear-mip0";
    rg::PassAttachment a;
    a.texture = t;
    a.load = r::LoadOp::Clear;
    clear.colors = {a};
    clear.execute = [](rg::PassContext&) {};
    (void)g.add_pass(std::move(clear));
    g.export_resource(t, r::ResourceState::ShaderRead);
    JAGE_CHECK(g.compile());
    const rg::FrameData& d = g.frame_data();
    std::printf("    write-mip1 culled %d, clear-mip0 culled %d\n", pass(d, "write-mip1").culled ? 1 : 0, pass(d, "clear-mip0").culled ? 1 : 0);
    JAGE_CHECK(!pass(d, "write-mip1").culled && !pass(d, "clear-mip0").culled);
    g.release();
    dev->destroy(tex);
    jage::jobs::stop();
}

// A copy-queue pass that runs on the graphics queue names the copy's states; left in Common, the copy promotes the target under the next
// barrier from Common (D3D12 debug layer id 527). The layer's messages over two frames: 0.
JAGE_TEST(execute, a_copy_pass_moved_to_the_graphics_queue_names_copy_states_and_the_layer_stays_silent) {
    r::DeviceDesc dd;
    dd.validation = true;
    std::unique_ptr<r::Device> dev = jage::test::create_native_device(dd, "copy pass on the graphics queue");
    if (!dev) return;
    jage::jobs::start();
    r::TextureDesc td;
    td.width = td.height = 8;
    td.format = r::Format::R32Float;
    td.usage = r::TextureUsage::RenderTarget | r::TextureUsage::Sampled | r::TextureUsage::CopySource;
    td.name = "copied";
    const r::TextureHandle tex = dev->create_texture(td);
    r::BufferDesc bd;
    bd.size = static_cast<std::uint64_t>(r::texture_copy_pitch(8 * 4)) * 8;
    bd.memory = r::MemoryKind::Readback;
    bd.usage = r::BufferUsage::CopyDest;
    bd.name = "copied-readback";
    const r::BufferHandle readback = dev->create_buffer(bd);
    rg::Graph g(*dev);
    g.set_gpu_timing(rg::GpuTiming::Off);
    const std::uint64_t before = r::validation_count_in_process().messages;
    // frame 1 leaves the target a render target; frame 2 copies it first (no graphics pass before it to take the transition), then samples it
    r::ResourceState state = r::ResourceState::Common;
    for (int frame = 0; frame < 2; ++frame) {
        g.begin();
        const rg::TextureId t = g.import_texture(tex, state, "copied");
        const rg::TextureId shown = g.create_texture(td);
        if (frame == 0) {
            rg::PassDesc fill;
            fill.name = "fill";
            rg::PassAttachment a;
            a.texture = t;
            a.load = r::LoadOp::Clear;
            a.store = r::StoreOp::Store;
            fill.colors = {a};
            fill.execute = [](rg::PassContext&) {};
            (void)g.add_pass(std::move(fill));
            g.export_resource(t, r::ResourceState::RenderTarget);
        } else {
            rg::PassDesc copy;
            copy.name = "readback";
            copy.queue = r::QueueType::Copy;
            copy.reads = {rg::ResourceUse{t, rg::Access::CopySource}};
            copy.side_effects = true;
            copy.execute = [t, readback](rg::PassContext& ctx) { ctx.list.copy_texture_to_buffer(ctx.texture(t), r::TextureRegion{}, readback, 0, r::texture_copy_pitch(8 * 4)); };
            (void)g.add_pass(std::move(copy));
            rg::PassDesc view;
            view.name = "view";
            view.reads = {rg::ResourceUse{t, rg::Access::ShaderRead}};
            rg::PassAttachment v;
            v.texture = shown;
            v.load = r::LoadOp::Clear;
            v.store = r::StoreOp::Store;
            view.colors = {v};
            view.side_effects = true;
            view.execute = [](rg::PassContext&) {};
            (void)g.add_pass(std::move(view));
            g.export_resource(t, r::ResourceState::ShaderRead);
        }
        JAGE_CHECK(g.compile());
        if (frame == 1) JAGE_CHECK(pass(g.frame_data(), "readback").queue == r::QueueType::Graphics);
        g.execute();
        dev->wait_idle();
        state = frame == 0 ? r::ResourceState::RenderTarget : r::ResourceState::ShaderRead;
    }
    const r::ValidationCount after = r::validation_count_in_process();
    std::printf("    %u devices under a counting layer, %llu layer messages over the two frames\n", after.devices, static_cast<unsigned long long>(after.messages - before));
    JAGE_CHECK(after.messages == before);
    g.release();
    dev->destroy(readback);
    dev->destroy(tex);
    dev->wait_idle();
    jage::jobs::stop();
}

// The same chain on the native device writes the box-filtered mips (exact in RGBA32Float) under the platform validation layer.
JAGE_TEST(execute, storage_writes_of_one_mip_each_produce_the_mip_chain) {
    r::DeviceDesc dd;
    dd.validation = true;
    std::unique_ptr<r::Device> dev = jage::test::create_native_device(dd, "storage mip chain");
    if (!dev) return;
    if (!dev->capabilities().compute || !dev->capabilities().storage_textures) {
        std::printf("    the device has no %s: storage mip chain is not checked\n", dev->capabilities().compute ? "storage_textures" : "compute");
        return;
    }
    if (!dev->supports_format(r::Format::RGBA32Float, r::TextureUsage::Storage)) {
        std::printf("    the device does not support RGBA32Float storage textures: storage mip chain is not checked\n");
        return;
    }
    ChainShader shader;
    JAGE_CHECK(chain_shader(*dev, shader));
    if (!shader.pipeline.valid()) return;
    jage::jobs::start();
    r::TextureDesc td;
    td.format = r::Format::RGBA32Float;
    td.width = td.height = 8;
    td.mips = 4;
    td.usage = r::TextureUsage::Sampled | r::TextureUsage::Storage | r::TextureUsage::CopyDest | r::TextureUsage::CopySource;
    td.name = "chain";
    const r::TextureHandle tex = dev->create_texture(td);
    const std::uint32_t pitch = r::texture_copy_pitch(8 * 16);
    r::BufferDesc bd;
    bd.size = static_cast<std::uint64_t>(pitch) * 8;
    bd.usage = r::BufferUsage::CopySource;
    bd.memory = r::MemoryKind::Upload;
    bd.name = "chain-upload";
    const r::BufferHandle upload = dev->create_buffer(bd);
    auto* texels = static_cast<std::uint8_t*>(dev->map(upload));
    for (std::uint32_t y = 0; y < 8; ++y)
        for (std::uint32_t x = 0; x < 8; ++x) {
            const float v[4] = {static_cast<float>(x), static_cast<float>(y), static_cast<float>(x * y), 1.0f};
            std::memcpy(texels + y * pitch + x * 16, v, 16);
        }
    dev->unmap(upload);
    rg::Graph g(*dev);
    g.set_gpu_timing(rg::GpuTiming::Off);
    g.begin();
    (void)mip_chain(g, tex, upload, &shader);
    JAGE_CHECK(g.compile());
    g.execute();
    dev->wait_idle();
    // mip 2 is 2 x 2: texel (x, y) averages the 4 x 4 block at (4x, 4y) of mip 0
    r::BufferDesc rb;
    rb.size = r::texture_copy_pitch(2 * 16) * 2;
    rb.usage = r::BufferUsage::CopyDest;
    rb.memory = r::MemoryKind::Readback;
    rb.name = "chain-readback";
    const r::BufferHandle back = dev->create_buffer(rb);
    r::CommandList* cl = dev->create_command_list(r::QueueType::Graphics, "chain-readback");
    cl->begin();
    const r::TextureBarrier to_copy[] = {{tex, r::ResourceState::ShaderRead, r::ResourceState::CopySource}};
    cl->barrier(to_copy, {});
    r::TextureRegion region;
    region.mip = 2;
    region.width = region.height = 2;
    cl->copy_texture_to_buffer(tex, region, back, 0, r::texture_copy_pitch(2 * 16));
    cl->end();
    r::CommandList* lists[] = {cl};
    dev->wait(r::QueueType::Graphics, dev->submit(r::QueueType::Graphics, lists));
    const auto* got = static_cast<const std::uint8_t*>(dev->map(back));
    std::uint32_t wrong = 0;
    for (std::uint32_t y = 0; y < 2; ++y)
        for (std::uint32_t x = 0; x < 2; ++x) {
            float v[4];
            std::memcpy(v, got + y * r::texture_copy_pitch(2 * 16) + x * 16, 16);
            float xy = 0;
            for (std::uint32_t j = 0; j < 4; ++j) for (std::uint32_t i = 0; i < 4; ++i) xy += static_cast<float>((4 * x + i) * (4 * y + j));
            if (v[0] != 4.0f * static_cast<float>(x) + 1.5f || v[1] != 4.0f * static_cast<float>(y) + 1.5f || v[2] != xy / 16.0f || v[3] != 1.0f) ++wrong;
        }
    dev->unmap(back);
    JAGE_CHECK(wrong == 0);
    g.release();
    dev->destroy_command_list(cl);
    dev->destroy(back);
    dev->destroy(upload);
    dev->destroy(tex);
    dev->destroy(shader.pipeline);
    dev->wait_idle();
    jage::jobs::stop();
}

// A device without Capabilities::storage_textures or Capabilities::compute skips the storage mip test without touching compute pipelines or storage textures.
JAGE_TEST(execute, storage_mip_test_skips_when_device_lacks_storage_textures) {
    if (r::has_external_backend()) { std::printf("    an external backend is already registered: skipped\n"); return; }
    static std::atomic<std::uint32_t> pipeline_attempts{0};
    static std::atomic<std::uint32_t> storage_texture_attempts{0};
    static std::atomic<bool> hide_compute{false};
    struct MaskedStorageDevice final : r::testing::ForwardingDevice {
        r::Capabilities masked_caps;
        explicit MaskedStorageDevice(std::unique_ptr<r::Device> inner, bool no_compute)
            : ForwardingDevice(std::move(inner), "no-storage-test"), masked_caps(ForwardingDevice::capabilities()) {
            masked_caps.compute = !no_compute;
            masked_caps.storage_textures = false;
        }
        const r::Capabilities& capabilities() const noexcept override { return masked_caps; }
        bool supports_format(r::Format f, std::uint32_t u) const noexcept override {
            if ((u & r::TextureUsage::Storage) != 0) return false;
            return ForwardingDevice::supports_format(f, u);
        }
        r::PipelineHandle create_compute_pipeline(const r::ComputePipelineDesc&) override {
            pipeline_attempts.fetch_add(1);
            return {};
        }
        r::TextureHandle create_texture(const r::TextureDesc& d, std::span<const std::uint8_t> init) override {
            if ((d.usage & r::TextureUsage::Storage) != 0) {
                storage_texture_attempts.fetch_add(1);
                return {};
            }
            return ForwardingDevice::create_texture(d, init);
        }
    };
    const auto factory = [](const r::DeviceDesc& desc) -> std::unique_ptr<r::Device> {
        r::DeviceDesc nd = desc;
        nd.backend = r::Backend::Null;
        nd.prefer_native = false;
        std::unique_ptr<r::Device> inner = r::create_device(nd);
        return inner ? std::make_unique<MaskedStorageDevice>(std::move(inner), hide_compute.load()) : nullptr;
    };
    struct Unregister { ~Unregister() { r::unregister_external_backend(); } } guard;
    r::register_external_backend(r::ExternalBackendDesc{"no-storage-test", factory, true});
    for (const bool no_compute : {false, true}) {
        pipeline_attempts.store(0);
        storage_texture_attempts.store(0);
        hide_compute.store(no_compute);
        jage_test_execute_storage_writes_of_one_mip_each_produce_the_mip_chain();
        JAGE_CHECK(pipeline_attempts.load() == 0 && storage_texture_attempts.load() == 0);
    }
}

namespace {
// One pass of `samples` > 1: the forward pass's shape (MSAA colour resolved, MSAA depth dropped); else the shadow pass's (stored colour, dropped depth).
struct TileRun { std::uint64_t errors = 0; float covered = 0, open = 0; bool attachment_only = false; };
TileRun tile_memory_run(r::Device& dev, std::uint32_t side, std::uint32_t samples, std::uint32_t cells, std::uint32_t layers) {
    TileRun run;
    std::vector<r::ShaderBinding> vb, fb;
    const jage::shaders::Target target = r::shader_target(dev);
    std::unique_ptr<r::ShaderObject> vs = r::testing::flat_shader(dev, target, "vsMain", r::ShaderStage::Vertex, vb), fs = r::testing::flat_shader(dev, target, "fsMain", r::ShaderStage::Fragment, fb);
    JAGE_CHECK(vs != nullptr && fs != nullptr);
    if (vs == nullptr || fs == nullptr) return run;
    const r::VertexAttribute attribute{0, r::VertexFormat::Float3, 0, 0, "POSITION", 0};
    const r::VertexBufferLayout layout{12, false, false};
    r::GraphicsPipelineDesc pd;
    pd.vertex = vs.get();
    pd.fragment = fs.get();
    pd.attributes = std::span<const r::VertexAttribute>(&attribute, 1);
    pd.vertex_buffers = std::span<const r::VertexBufferLayout>(&layout, 1);
    pd.raster.cull = r::CullMode::None;
    pd.depth = r::DepthState{true, true, r::CompareOp::Less, {}};
    pd.color_formats[0] = r::Format::R32Float;
    pd.depth_format = r::Format::D32Float;
    pd.samples = samples;
    pd.name = "tile-memory";
    const r::PipelineHandle pipe = dev.create_graphics_pipeline(pd);
    // the lower left half of every cell of a cells x cells grid at depth 0, then one triangle over all of it at depth 0.75
    std::vector<float> v;
    v.reserve(static_cast<std::size_t>(cells) * cells * 9 + 9);
    const float step = 2.0f / static_cast<float>(cells);
    for (std::uint32_t y = 0; y < cells; ++y)
        for (std::uint32_t x = 0; x < cells; ++x) {
            const float x0 = -1.0f + step * static_cast<float>(x), y0 = -1.0f + step * static_cast<float>(y);
            const float tri[9] = {x0, y0, 0.0f, x0 + step, y0, 0.0f, x0, y0 + step, 0.0f};
            v.insert(v.end(), tri, tri + 9);
        }
    const float big[9] = {-1.0f, -1.0f, 0.75f, 3.0f, -1.0f, 0.75f, -1.0f, 3.0f, 0.75f};
    v.insert(v.end(), big, big + 9);
    r::BufferDesc bd;
    bd.size = v.size() * sizeof(float);
    bd.usage = r::BufferUsage::Vertex;
    bd.name = "tile-memory-grid";
    const r::BufferHandle grid = dev.create_buffer(bd, std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t*>(v.data()), bd.size));
    r::TextureDesc ad;
    ad.width = ad.height = side;
    ad.format = r::Format::R32Float;
    ad.usage = r::TextureUsage::RenderTarget | r::TextureUsage::CopySource;
    ad.name = "tile-memory-atlas";
    const r::TextureHandle atlas = dev.create_texture(ad);
    JAGE_CHECK(pipe.valid() && grid.valid() && atlas.valid());
    if (!pipe.valid() || !grid.valid() || !atlas.valid()) return run;
    const std::uint64_t before = dev.gpu_errors();
    rg::Graph g(dev);
    g.set_gpu_timing(rg::GpuTiming::Off);
    g.begin();
    const rg::TextureId atlas_id = g.import_texture(atlas, r::ResourceState::Common, "tile-memory-atlas");
    r::TextureDesc dd;
    dd.width = dd.height = side;
    dd.format = r::Format::D32Float;
    dd.samples = samples;
    dd.usage = r::TextureUsage::DepthStencil;
    dd.name = "tile-memory-depth";
    rg::PassDesc p;
    p.name = "tile-memory";
    rg::PassAttachment a;
    a.texture = atlas_id;
    a.clear[0] = a.clear[1] = a.clear[2] = a.clear[3] = 1;
    if (samples > 1) {
        r::TextureDesc md = dd;
        md.format = r::Format::R32Float;
        md.usage = r::TextureUsage::RenderTarget;
        md.name = "tile-memory-msaa";
        a.texture = g.create_texture(md);
        a.resolve = atlas_id;
        a.store = r::StoreOp::DontCare;
    }
    p.colors = {a};
    p.depth.texture = g.create_texture(dd);
    p.depth.store = r::StoreOp::DontCare;
    const std::uint32_t grid_vertices = cells * cells * 3;
    p.execute = [&](rg::PassContext& ctx) {
        ctx.list.set_viewport(r::Viewport{0, 0, static_cast<float>(side), static_cast<float>(side), 0, 1});
        ctx.list.set_scissor(r::Rect{0, 0, side, side});
        ctx.list.set_pipeline(pipe);
        ctx.list.set_vertex_buffer(0, grid, 0);
        const float near_push[8] = {0.5f, 0.5f, 0.5f, 1.0f, 0, 0, 0, 0};
        ctx.list.push_constants(std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t*>(near_push), sizeof near_push));
        ctx.list.draw(grid_vertices, layers, 0, 0);
        const float far_push[8] = {0.75f, 0.75f, 0.75f, 1.0f, 0, 0, 0, 0};
        ctx.list.push_constants(std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t*>(far_push), sizeof far_push));
        ctx.list.draw(3, 1, grid_vertices, 0);
    };
    (void)g.add_pass(std::move(p));
    g.export_resource(atlas_id, r::ResourceState::CopySource);
    JAGE_CHECK(g.compile());
    for (const rg::ResourceStats& rs : g.frame_data().resources) if (rs.name == "tile-memory-depth") run.attachment_only = rs.attachment_only;
    g.execute();
    dev.wait_idle();
    run.errors = dev.gpu_errors() - before;
    // a covered texel keeps the grid's 0.5 where the far triangle lies behind it, an open one takes the far triangle's 0.75
    const std::uint32_t cell = side / cells, pitch = r::texture_copy_pitch(cell * 4);
    r::BufferDesc rb;
    rb.size = static_cast<std::uint64_t>(pitch) * cell;
    rb.usage = r::BufferUsage::CopyDest;
    rb.memory = r::MemoryKind::Readback;
    rb.name = "tile-memory-readback";
    const r::BufferHandle back = dev.create_buffer(rb);
    r::CommandList* cl = dev.create_command_list(r::QueueType::Graphics, "tile-memory-readback");
    cl->begin();
    r::TextureRegion region;
    region.x = region.y = side - cell;
    region.width = region.height = cell;
    cl->copy_texture_to_buffer(atlas, region, back, 0, pitch);
    cl->end();
    r::CommandList* lists[] = {cl};
    dev.wait(r::QueueType::Graphics, dev.submit(r::QueueType::Graphics, lists));
    if (const auto* texels = static_cast<const std::uint8_t*>(dev.map(back)); texels != nullptr) {
        std::memcpy(&run.covered, texels + static_cast<std::size_t>(cell - 2) * pitch + 4, 4);
        std::memcpy(&run.open, texels + pitch + static_cast<std::size_t>(cell - 2) * 4, 4);
        dev.unmap(back);
    }
    g.release();
    dev.destroy_command_list(cl);
    dev.destroy(back);
    dev.destroy(atlas);
    dev.destroy(grid);
    dev.destroy(pipe);
    dev.wait_idle();
    return run;
}
}  // namespace

// Acceptance (manual 08, "Why Metal makes no memoryless attachment"): passes of the shadow and the forward shape with twice the geometry
// that failed a memoryless depth on the M5 Pro (Apple's parameter buffer ran out) end without a failed command buffer, and their depth test holds.
JAGE_TEST(tilememory, a_pass_past_the_parameter_buffer_ends_without_a_failed_command_buffer_and_keeps_its_depth) {
    std::unique_ptr<r::Device> dev = r::create_device(r::DeviceDesc{});
    if (dev == nullptr || dev->capabilities().backend != r::Backend::Metal) { std::printf("    not a Metal device: skipped\n"); return; }
    jage::jobs::start();
    struct Case { const char* shape; std::uint32_t side, samples, cells, layers; };
    const Case cases[] = {{"shadow", 1024, 1, 16, 262144}, {"forward", 1024, r::supported_samples(dev->capabilities(), 4), 8, 262144}};
    for (const Case& c : cases) {
        const TileRun run = tile_memory_run(*dev, c.side, c.samples, c.cells, c.layers);
        std::printf("    %s shape, %u x %u, %u samples: %llu triangles, depth attachment only %d, %llu failed command buffers, covered texel %g, open texel %g\n", c.shape, c.side, c.side,
                    c.samples, static_cast<unsigned long long>(c.cells) * c.cells * c.layers, run.attachment_only, static_cast<unsigned long long>(run.errors), static_cast<double>(run.covered),
                    static_cast<double>(run.open));
        JAGE_CHECK(run.attachment_only);
        JAGE_CHECK(run.errors == 0);
        JAGE_CHECK(run.covered == 0.5f && run.open == 0.75f);
    }
    jage::jobs::stop();
}

// Graph::declaration: 0 before the first begin, a new number at every begin, increasing across graphs and for the same graph begun again
// in one frame, so a source that keeps resource ids (the water's) knows when they name nothing in the declaration at hand.
JAGE_TEST(compile, every_begin_is_a_declaration_of_its_own) {
    auto dev = null_device();
    rg::Graph a(*dev), b(*dev);
    JAGE_CHECK(a.declaration() == 0 && b.declaration() == 0);
    dev->begin_frame();
    a.begin();
    const std::uint64_t first = a.declaration();
    b.begin();
    const std::uint64_t other = b.declaration();
    a.begin();
    const std::uint64_t again = a.declaration();
    std::printf("    declarations: %llu, another graph %llu, the first graph begun again in the same frame %llu\n", static_cast<unsigned long long>(first), static_cast<unsigned long long>(other),
                static_cast<unsigned long long>(again));
    JAGE_CHECK(first > 0 && other > first && again > other);
    {
        rg::Graph c(*dev);
        c.begin();
        JAGE_CHECK(c.declaration() > again);
    }
}

// Explicit resize trim(0) returns replaced targets at once while non-resize idle targets stay cached for kHeapIdleFrames.
JAGE_TEST(compile, a_run_of_resizes_returns_replaced_targets_to_the_device_at_once) {
    auto dev = null_device();
    rg::Graph g(*dev);
    struct Handles { r::TextureHandle color, depth, bloom, extra_last, opt; r::BufferHandle pyramid; };
    const auto run_frame = [&](std::uint32_t w, std::uint32_t h, bool with_opt, std::uint32_t bloom_mips) {
        dev->begin_frame();
        g.begin();
        r::TextureDesc cd;
        cd.width = w; cd.height = h; cd.format = r::Format::RGBA16Float;
        cd.usage = r::TextureUsage::RenderTarget | r::TextureUsage::Sampled;
        cd.name = "scene-color";
        const rg::TextureId color = g.create_texture(cd);
        r::TextureDesc dd;
        dd.width = w; dd.height = h; dd.format = r::Format::D32Float;
        dd.usage = r::TextureUsage::DepthStencil | r::TextureUsage::Sampled;
        dd.name = "scene-depth";
        const rg::TextureId depth = g.create_texture(dd);
        r::TextureDesc bd;
        bd.width = std::max(1u, w / 2); bd.height = std::max(1u, h / 2); bd.format = r::Format::RGBA16Float;
        bd.usage = r::TextureUsage::RenderTarget | r::TextureUsage::Sampled;
        bd.name = "bloom-0";
        const rg::TextureId bloom = g.create_texture(bd);
        std::vector<rg::TextureId> extra_bloom;
        for (std::uint32_t m = 1; m < bloom_mips; ++m) {
            r::TextureDesc md = bd;
            md.width = std::max(1u, w >> (m + 1)); md.height = std::max(1u, h >> (m + 1));
            md.name = "bloom-mip";
            extra_bloom.push_back(g.create_texture(md));
        }
        rg::TextureId opt{};
        if (with_opt) {
            r::TextureDesc od;
            od.width = w; od.height = h; od.format = r::Format::R8Unorm;
            od.usage = r::TextureUsage::RenderTarget | r::TextureUsage::Sampled;
            od.name = "optional-mask";
            opt = g.create_texture(od);
        }
        r::BufferDesc pbd;
        pbd.size = static_cast<std::uint64_t>(w) * h * 4;
        pbd.usage = r::BufferUsage::Storage;
        pbd.name = "depth-pyramid";
        const rg::BufferId pyramid = g.create_buffer(pbd);
        rg::PassDesc pass;
        pass.name = "main";
        pass.side_effects = true;
        pass.colors = {rg::PassAttachment{color, {}}};
        pass.depth = rg::PassDepth{depth};
        pass.writes = {rg::ResourceUse{bloom, rg::Access::RenderTarget}, rg::ResourceUse{pyramid, rg::Access::ShaderWrite}};
        for (const rg::TextureId e : extra_bloom) pass.writes.push_back(rg::ResourceUse{e, rg::Access::RenderTarget});
        if (with_opt) pass.writes.push_back(rg::ResourceUse{opt, rg::Access::RenderTarget});
        (void)g.add_pass(std::move(pass));
        JAGE_CHECK(g.compile());
        const Handles out{g.physical_texture(color), g.physical_texture(depth), g.physical_texture(bloom),
                          extra_bloom.empty() ? r::TextureHandle{} : g.physical_texture(extra_bloom.back()),
                          with_opt ? g.physical_texture(opt) : r::TextureHandle{}, g.physical_buffer(pyramid)};
        dev->end_frame();
        return out;
    };
    // steady size: an optional pass omitted for one frame stays cached and is reused without reallocation
    const Handles steady1 = run_frame(1280, 720, true, 1);
    (void)run_frame(1280, 720, false, 1);
    JAGE_CHECK(dev->alive(steady1.opt));
    // without trim(0), compiling a second size of the same texture kind keeps the previous size cached (e.g. moving/still scale pair)
    const Handles other_size = run_frame(640, 360, false, 1);
    JAGE_CHECK(dev->alive(steady1.color) && dev->alive(steady1.depth) && dev->alive(other_size.color));
    const Handles steady3 = run_frame(1280, 720, true, 1);
    JAGE_CHECK(steady3.opt == steady1.opt && steady3.color == steady1.color && dev->alive(other_size.color));

    // 80 resizes across 200x150..1400x850 with resize trim(0): every previous size retires on the resize frame
    Handles prev = steady3;
    std::uint32_t retired_all = 0, stuck = 0;
    std::uint32_t seed = 0x12345678u;
    for (int i = 0; i < 80; ++i) {
        seed = seed * 1664525u + 1013904223u;
        const std::uint32_t w = 200u + (seed % 1201u);
        seed = seed * 1664525u + 1013904223u;
        const std::uint32_t h = 150u + (seed % 701u);
        g.trim(0);
        const Handles now = run_frame(w, h, false, 1);
        const bool gone = !dev->alive(prev.color) && !dev->alive(prev.depth) && !dev->alive(prev.bloom) && !dev->alive(prev.pyramid);
        if (gone) ++retired_all;
        else ++stuck;
        prev = now;
    }
    // explicit trim(0) also drops targets when a shrink drops mip levels without creating new textures of that kind
    const Handles big = run_frame(1280, 720, false, 4);
    g.trim(0);
    const Handles small = run_frame(640, 360, false, 2);
    const bool shrunk_gone = !dev->alive(big.color) && !dev->alive(big.depth) && !dev->alive(big.extra_last) && small.color == big.bloom;
    std::printf("    80 resizes: %u retired at once, %u stuck; trim(0) shrink retired=%d (final %u physicals)\n",
                retired_all, stuck, shrunk_gone ? 1 : 0, g.frame_data().physical_count);
    JAGE_CHECK(retired_all == 80 && stuck == 0 && shrunk_gone && dev->alive(small.color));
}

// release_idle returns unused frame-heap resources immediately without another compile while keeping active ones resident.
JAGE_TEST(execute, release_idle_frees_unused_heap_resources_and_keeps_active_ones) {
    std::unique_ptr<r::Device> dev = null_device();
    rg::Graph g(*dev);
    auto run_frame = [&](bool with_shadow) {
        dev->begin_frame();
        g.begin();
        r::TextureDesc cd;
        cd.width = 256; cd.height = 256; cd.format = r::Format::RGBA8Unorm;
        cd.usage = r::TextureUsage::RenderTarget | r::TextureUsage::Sampled; cd.name = "color";
        const rg::TextureId color = g.create_texture(cd);
        rg::TextureId shadow;
        if (with_shadow) {
            r::TextureDesc sd;
            sd.width = 512; sd.height = 512; sd.format = r::Format::D32Float;
            sd.usage = r::TextureUsage::DepthStencil; sd.name = "shadow-depth";
            shadow = g.create_texture(sd);
            rg::PassDesc sp;
            sp.name = "shadow"; sp.depth.texture = shadow; sp.side_effects = true;
            (void)g.add_pass(std::move(sp));
        }
        rg::PassDesc cp;
        rg::PassAttachment ca; ca.texture = color;
        cp.name = "draw"; cp.colors.push_back(ca); cp.side_effects = true;
        (void)g.add_pass(std::move(cp));
        JAGE_CHECK(g.compile());
        const r::TextureHandle ch = g.physical_texture(color);
        const r::TextureHandle sh = shadow.valid() ? g.physical_texture(shadow) : r::TextureHandle{};
        g.execute();
        dev->end_frame();
        return std::pair<r::TextureHandle, r::TextureHandle>{ch, sh};
    };
    const auto [c1, s1] = run_frame(true);
    JAGE_CHECK(dev->alive(c1) && dev->alive(s1));
    const auto [c2, s2] = run_frame(false);
    JAGE_CHECK(c2 == c1 && !s2.valid() && dev->alive(c1) && dev->alive(s1));
    g.release_idle();
    JAGE_CHECK(dev->alive(c1) && !dev->alive(s1));
    // Idempotent, and active targets stay reused on subsequent frames while kHeapIdleFrames remains intact.
    g.release_idle();
    const auto [c3, s3] = run_frame(true);
    JAGE_CHECK(c3 == c1 && dev->alive(s3) && s3 != s1);
    const auto [c4, s4] = run_frame(false);
    JAGE_CHECK(c4 == c1 && !s4.valid() && dev->alive(s3));
}

// Native GPU resize storms: every replaced target goes back to the device, so the graph's textures end at the steady set, not at 80 sizes.
JAGE_TEST(execute, a_resize_storm_on_a_native_device_bounds_allocated_texture_memory) {
    r::DeviceDesc dd;
    dd.validation = true;
    std::unique_ptr<r::Device> dev = jage::test::create_native_device(dd, "resize storm");
    if (dev == nullptr) return;
    const std::uint64_t base_bytes = dev->allocated_bytes();
    rg::Graph g(*dev);
    // the textures' own bytes: allocated_bytes() counts the shared memory blocks behind them, whose number depends on when the GPU finishes a frame
    struct Held { std::uint64_t live = 0, deferred = 0; std::uint32_t textures = 0; };
    const auto held = [&dev] {
        Held h;
        for (const r::MemoryUse& u : dev->memory_by_name()) {
            if (u.kind != r::MemoryUse::Kind::Texture || !u.name.starts_with("storm-")) continue;
            (u.deferred ? h.deferred : h.live) += u.bytes;
            if (!u.deferred) h.textures += u.count;
        }
        return h;
    };
    const auto frame = [&](std::uint32_t w, std::uint32_t h) {
        dev->begin_frame();
        g.begin();
        r::TextureDesc cd;
        cd.width = w; cd.height = h; cd.format = r::Format::RGBA16Float;
        cd.usage = r::TextureUsage::RenderTarget | r::TextureUsage::Sampled;
        cd.name = "storm-color";
        const rg::TextureId color = g.create_texture(cd);
        r::TextureDesc nd = cd;
        nd.name = "storm-normals";
        const rg::TextureId normals = g.create_texture(nd);
        r::TextureDesc depth_d;
        depth_d.width = w; depth_d.height = h; depth_d.format = r::Format::D32Float;
        depth_d.usage = r::TextureUsage::DepthStencil | r::TextureUsage::Sampled;
        depth_d.name = "storm-depth";
        const rg::TextureId depth = g.create_texture(depth_d);
        r::TextureDesc bd = cd;
        bd.width = std::max(1u, w / 2); bd.height = std::max(1u, h / 2);
        bd.name = "storm-bloom";
        const rg::TextureId bloom = g.create_texture(bd);
        rg::PassDesc p0;
        p0.name = "clear";
        p0.side_effects = true;
        p0.colors = {rg::PassAttachment{color, {}}, rg::PassAttachment{normals, {}}};
        p0.depth = rg::PassDepth{depth};
        (void)g.add_pass(std::move(p0));
        rg::PassDesc p1;
        p1.name = "bloom";
        p1.side_effects = true;
        p1.reads = {rg::ResourceUse{color, rg::Access::ShaderRead}, rg::ResourceUse{normals, rg::Access::ShaderRead}};
        p1.colors = {rg::PassAttachment{bloom, {}}};
        (void)g.add_pass(std::move(p1));
        JAGE_CHECK(g.compile());
        g.execute();
        dev->end_frame();
    };
    for (int i = 0; i < 4; ++i) frame(1280, 720);
    const Held steady = held();
    JAGE_CHECK(steady.textures == 4 && steady.live > 0);
    // the largest set, 1400x850: 2x RGBA16F (16 B/px) + D32F (4 B/px) + half-res RGBA16F (2 B/px) = 22 B/px, and a sixteenth for the device's alignment
    const std::uint64_t max_set_bytes = 1400ull * 850ull * 22ull / 16ull * 17ull;
    const std::uint64_t in_flight = std::max<std::uint64_t>(1, dev->frames_in_flight());
    std::uint32_t seed = 0x51F02860u;
    for (int storm = 0; storm < 3; ++storm) {
        Held peak;
        for (int i = 0; i < 80; ++i) {
            seed = seed * 1664525u + 1013904223u;
            const std::uint32_t w = 200u + (seed % 1201u);
            seed = seed * 1664525u + 1013904223u;
            const std::uint32_t h = 150u + (seed % 701u);
            g.trim(0);
            frame(w, h);
            const Held now = held();
            peak = {std::max(peak.live, now.live), std::max(peak.deferred, now.deferred), std::max(peak.textures, now.textures)};
        }
        g.trim(0);
        for (int i = 0; i < 6; ++i) frame(1280, 720);
        dev->wait_idle();
        const Held after = held();
        const std::uint64_t blocks = dev->allocated_bytes();
        const auto mib = [](std::uint64_t bytes) { return static_cast<double>(bytes) / (1024.0 * 1024.0); };
        std::printf("    native resize storm %d (%s): steady %.2f MiB, peak %.2f MiB in %u textures and %.2f MiB deferred, after %.2f MiB in %u; the device holds %.2f MiB, %.2f before the graph\n",
                    storm + 1, r::backend_name(dev->capabilities().backend).data(), mib(steady.live), mib(peak.live), peak.textures, mib(peak.deferred), mib(after.live), after.textures, mib(blocks), mib(base_bytes));
        // the graph keeps the frame's own set; those before it wait for the frames in flight at most
        JAGE_CHECK(peak.textures == steady.textures && peak.live <= max_set_bytes);
        JAGE_CHECK(peak.deferred <= in_flight * max_set_bytes);
        JAGE_CHECK(after.live == steady.live && after.textures == steady.textures && after.deferred == 0);
        // a shared block is 64 MiB at most and an empty one goes back, but for a small spare (manual 08)
        JAGE_CHECK(blocks <= base_bytes + (after.textures + 1ull) * (64ull << 20));
    }
    g.release();
    dev->wait_idle();
}

// Alternating between two sizes (editor moving/still scale sets, camera graphs) reuses both pooled sets without recreating targets.
JAGE_TEST(compile, a_graph_alternating_two_sizes_reuses_both_sets_without_recreating) {
    struct CountingDevice final : jage::rhi::testing::ForwardingDevice {
        std::uint32_t texture_creates = 0;
        explicit CountingDevice(std::unique_ptr<r::Device> inner) : ForwardingDevice(std::move(inner), "counting-null") {}
        r::TextureHandle create_texture(const r::TextureDesc& d, std::span<const std::uint8_t> i) override {
            ++texture_creates;
            return ForwardingDevice::create_texture(d, i);
        }
    };
    CountingDevice dev(null_device());
    rg::Graph g(dev);
    const auto compile_at = [&](std::uint32_t w, std::uint32_t h) {
        dev.begin_frame();
        g.begin();
        r::TextureDesc cd;
        cd.width = w; cd.height = h; cd.format = r::Format::RGBA16Float;
        cd.usage = r::TextureUsage::RenderTarget | r::TextureUsage::Sampled;
        cd.name = "scene-color";
        const rg::TextureId color = g.create_texture(cd);
        r::TextureDesc dd;
        dd.width = w; dd.height = h; dd.format = r::Format::D32Float;
        dd.usage = r::TextureUsage::DepthStencil | r::TextureUsage::Sampled;
        dd.name = "scene-depth";
        const rg::TextureId depth = g.create_texture(dd);
        rg::PassDesc p;
        p.name = "main";
        p.side_effects = true;
        p.colors = {rg::PassAttachment{color, {}}};
        p.depth = rg::PassDepth{depth};
        (void)g.add_pass(std::move(p));
        JAGE_CHECK(g.compile());
        dev.end_frame();
    };
    compile_at(1920, 1080);
    compile_at(960, 540);
    const std::uint32_t after_two = dev.texture_creates;
    for (int i = 0; i < 8; ++i) compile_at((i & 1) == 0 ? 1920u : 960u, (i & 1) == 0 ? 1080u : 540u);
    const std::uint32_t extra = dev.texture_creates - after_two;
    std::printf("    alternating sizes: %u creates in first two compiles, %u extra creates across 8 switches\n", after_two, extra);
    JAGE_CHECK(after_two == 4 && extra == 0);
}

// Pooled command lists take the name of their current pass on every frame so GPU logs never report a stale pass label.
JAGE_TEST(execute, a_reused_command_list_takes_its_current_pass_name) {
    const auto check_device = [](r::Device& dev, const char* tag) {
        rg::Graph g(dev);
        auto run_passes = [&](std::initializer_list<const char*> names) {
            std::vector<std::pair<const r::CommandList*, std::string>> seen(names.size());
            dev.begin_frame();
            g.begin();
            std::size_t idx = 0;
            for (const char* name : names) {
                rg::PassDesc pd;
                pd.name = name;
                pd.queue = r::QueueType::Graphics;
                pd.side_effects = true;
                pd.execute = [&seen, idx](rg::PassContext& ctx) { seen[idx] = {&ctx.list, std::string(ctx.list.name())}; };
                (void)g.add_pass(std::move(pd));
                ++idx;
            }
            JAGE_CHECK(g.compile());
            g.execute();
            dev.end_frame();
            return seen;
        };
        const auto f1 = run_passes({"depth-pyramid-1"});
        const auto f2 = run_passes({"depth-normals"});
        const auto f3 = run_passes({"shadow-map", "main-pass"});
        const auto f4 = run_passes({"main-pass", "shadow-map"});
        std::printf("    %s: f1=%s f2=%s (reused=%d) f3=(%s,%s) f4=(%s,%s)\n", tag, f1[0].second.c_str(), f2[0].second.c_str(),
                    f2[0].first == f1[0].first ? 1 : 0, f3[0].second.c_str(), f3[1].second.c_str(), f4[0].second.c_str(), f4[1].second.c_str());
        JAGE_CHECK(f1[0].second == "depth-pyramid-1");
        JAGE_CHECK(f2[0].first == f1[0].first && f2[0].second == "depth-normals");
        JAGE_CHECK(f3[0].first == f1[0].first && f3[0].second == "shadow-map");
        JAGE_CHECK(f3[1].first != f1[0].first && f3[1].second == "main-pass");
        JAGE_CHECK(f4[0].first == f1[0].first && f4[0].second == "main-pass");
        JAGE_CHECK(f4[1].first == f3[1].first && f4[1].second == "shadow-map");
        dev.wait_idle();
        g.release();
    };
    auto null_dev = null_device();
    check_device(*null_dev, "null");
    r::DeviceDesc dd;
    dd.validation = true;
    std::unique_ptr<r::Device> native = jage::test::create_native_device(dd, "reused command list name");
    if (native != nullptr) check_device(*native, "native");
}


// Copy-queue passes sharing a resource with a write move the later pass to graphics so a wait and barrier order them.
JAGE_TEST(execute, copy_queue_passes_sharing_a_texture_with_a_write_are_ordered) {
    WaitRecorder dev;
    r::TextureDesc td;
    td.width = 8;
    td.height = 8;
    td.format = r::Format::RGBA8Unorm;
    td.usage = r::TextureUsage::CopySource | r::TextureUsage::CopyDest;
    const r::TextureHandle src_a = dev.create_texture(td, {});
    const r::TextureHandle src_b = dev.create_texture(td, {});
    const r::TextureHandle dst_a = dev.create_texture(td, {});
    const r::TextureHandle dst_b = dev.create_texture(td, {});
    auto has_wait = [&](std::size_t before_submit, r::QueueType on_queue, std::uint64_t val) {
        for (const WaitRecorder::Wait& w : dev.waits)
            if (w.before == before_submit && w.on == on_queue && w.value == val) return true;
        return false;
    };
    auto copy_pass = [](const char* name, rg::TextureId src, rg::TextureId dst) {
        rg::PassDesc pd;
        pd.name = name;
        pd.queue = r::QueueType::Copy;
        pd.reads = {rg::ResourceUse{src, rg::Access::CopySource}};
        pd.writes = {rg::ResourceUse{dst, rg::Access::CopyDest}};
        pd.side_effects = true;
        pd.execute = [src, dst](rg::PassContext& ctx) {
            ctx.list.copy_texture(ctx.texture(src), r::TextureRegion{}, ctx.texture(dst), r::TextureRegion{});
        };
        return pd;
    };
    rg::Graph g(dev);
    // WAW: three copy passes writing one target alternate Copy -> Graphics -> Copy with waits between every pair.
    dev.submits.clear();
    dev.waits.clear();
    dev.begin_frame();
    g.begin();
    {
        const rg::TextureId ia = g.import_texture(src_a, r::ResourceState::Common, "src-a");
        const rg::TextureId ib = g.import_texture(src_b, r::ResourceState::Common, "src-b");
        const rg::TextureId od = g.import_texture(dst_a, r::ResourceState::Common, "dst-a");
        (void)g.add_pass(copy_pass("waw-0", ia, od));
        (void)g.add_pass(copy_pass("waw-1", ib, od));
        (void)g.add_pass(copy_pass("waw-2", ia, od));
        JAGE_CHECK(g.compile());
        g.execute();
    }
    dev.end_frame();
    {
        const rg::FrameData& d = g.frame_data();
        const rg::PassStats& p0 = pass(d, "waw-0");
        const rg::PassStats& p1 = pass(d, "waw-1");
        const rg::PassStats& p2 = pass(d, "waw-2");
        const bool w01 = dev.submits.size() == 3 && has_wait(1, r::QueueType::Copy, dev.submits[0].value);
        const bool w12 = dev.submits.size() == 3 && has_wait(2, r::QueueType::Graphics, dev.submits[1].value);
        std::printf("    waw: batches=%zu q=(%d,%d,%d) b=(%u,%u,%u) w01=%d w12=%d barriers=%u\n", d.batches.size(),
                    static_cast<int>(p0.queue), static_cast<int>(p1.queue), static_cast<int>(p2.queue),
                    p0.batch, p1.batch, p2.batch, w01 ? 1 : 0, w12 ? 1 : 0, d.barrier_count);
        JAGE_CHECK(d.batches.size() == 3);
        JAGE_CHECK(p0.queue == r::QueueType::Copy && p1.queue == r::QueueType::Graphics && p2.queue == r::QueueType::Copy);
        JAGE_CHECK(p0.batch == 0 && p1.batch == 1 && p2.batch == 2);
        JAGE_CHECK(w01 && w12 && d.barrier_count >= 2);
    }
    // RAW: write then read on the same texture orders the reader onto graphics waiting on copy.
    dev.submits.clear();
    dev.waits.clear();
    dev.begin_frame();
    g.begin();
    {
        const rg::TextureId ia = g.import_texture(src_a, r::ResourceState::Common, "src-a");
        const rg::TextureId mid = g.import_texture(dst_a, r::ResourceState::Common, "mid");
        const rg::TextureId od = g.import_texture(dst_b, r::ResourceState::Common, "dst-b");
        (void)g.add_pass(copy_pass("raw-write", ia, mid));
        (void)g.add_pass(copy_pass("raw-read", mid, od));
        JAGE_CHECK(g.compile());
        g.execute();
    }
    dev.end_frame();
    {
        const rg::FrameData& d = g.frame_data();
        const bool w = dev.submits.size() == 2 && has_wait(1, r::QueueType::Copy, dev.submits[0].value);
        std::printf("    raw: batches=%zu w=%d\n", d.batches.size(), w ? 1 : 0);
        JAGE_CHECK(d.batches.size() == 2 && pass(d, "raw-write").queue == r::QueueType::Copy && pass(d, "raw-read").queue == r::QueueType::Graphics && w);
    }
    // WAR: read then write on the same texture orders the writer onto graphics waiting on copy.
    dev.submits.clear();
    dev.waits.clear();
    dev.begin_frame();
    g.begin();
    {
        const rg::TextureId ia = g.import_texture(src_a, r::ResourceState::Common, "src-a");
        const rg::TextureId ib = g.import_texture(src_b, r::ResourceState::Common, "src-b");
        const rg::TextureId od = g.import_texture(dst_b, r::ResourceState::Common, "dst-b");
        (void)g.add_pass(copy_pass("war-read", ia, od));
        (void)g.add_pass(copy_pass("war-write", ib, ia));
        JAGE_CHECK(g.compile());
        g.execute();
    }
    dev.end_frame();
    {
        const rg::FrameData& d = g.frame_data();
        const bool w = dev.submits.size() == 2 && has_wait(1, r::QueueType::Copy, dev.submits[0].value);
        std::printf("    war: batches=%zu w=%d\n", d.batches.size(), w ? 1 : 0);
        JAGE_CHECK(d.batches.size() == 2 && pass(d, "war-read").queue == r::QueueType::Copy && pass(d, "war-write").queue == r::QueueType::Graphics && w);
    }
    // Unrelated compute pass between two copy passes writing the same target still orders the second copy onto graphics.
    {
        r::BufferDesc ubd;
        ubd.size = 64;
        ubd.usage = r::BufferUsage::Storage;
        ubd.memory = r::MemoryKind::Device;
        const r::BufferHandle ubuf = dev.create_buffer(ubd, {});
        dev.submits.clear();
        dev.waits.clear();
        dev.begin_frame();
        g.begin();
        const rg::TextureId ia = g.import_texture(src_a, r::ResourceState::Common, "src-a");
        const rg::TextureId ib = g.import_texture(src_b, r::ResourceState::Common, "src-b");
        const rg::TextureId od = g.import_texture(dst_a, r::ResourceState::Common, "dst-a");
        const rg::BufferId ub = g.import_buffer(ubuf, r::ResourceState::ShaderWrite, "ub");
        (void)g.add_pass(copy_pass("split-0", ia, od));
        rg::PassDesc cmp;
        cmp.name = "unrelated-compute";
        cmp.queue = r::QueueType::Compute;
        cmp.writes = {rg::ResourceUse{ub, rg::Access::ShaderWrite}};
        cmp.side_effects = true;
        cmp.execute = [](rg::PassContext&) {};
        (void)g.add_pass(std::move(cmp));
        (void)g.add_pass(copy_pass("split-1", ib, od));
        JAGE_CHECK(g.compile());
        g.execute();
        dev.end_frame();
        const rg::FrameData& d = g.frame_data();
        const bool w = dev.submits.size() == 3 && has_wait(2, r::QueueType::Copy, dev.submits[0].value);
        std::printf("    split: batches=%zu q2=%d w=%d\n", d.batches.size(), static_cast<int>(pass(d, "split-1").queue), w ? 1 : 0);
        JAGE_CHECK(d.batches.size() == 3 && pass(d, "split-0").queue == r::QueueType::Copy && pass(d, "split-1").queue == r::QueueType::Graphics && w);
        dev.destroy(ubuf);
    }
    // RAR and disjoint targets stay together in one copy batch with no waits.
    dev.submits.clear();
    dev.waits.clear();
    dev.begin_frame();
    g.begin();
    {
        const rg::TextureId ia = g.import_texture(src_a, r::ResourceState::Common, "src-a");
        const rg::TextureId da = g.import_texture(dst_a, r::ResourceState::Common, "dst-a");
        const rg::TextureId db = g.import_texture(dst_b, r::ResourceState::Common, "dst-b");
        (void)g.add_pass(copy_pass("rar-0", ia, da));
        (void)g.add_pass(copy_pass("rar-1", ia, db));
        JAGE_CHECK(g.compile());
        g.execute();
    }
    dev.end_frame();
    {
        const rg::FrameData& d = g.frame_data();
        std::printf("    rar: batches=%zu waits=%zu\n", d.batches.size(), dev.waits.size());
        JAGE_CHECK(d.batches.size() == 1 && pass(d, "rar-0").queue == r::QueueType::Copy && pass(d, "rar-1").queue == r::QueueType::Copy && dev.waits.empty());
    }
    g.release();
    dev.destroy(src_a);
    dev.destroy(src_b);
    dev.destroy(dst_a);
    dev.destroy(dst_b);
}
