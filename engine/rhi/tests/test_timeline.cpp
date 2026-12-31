// The queue timeline's kernel objects (manual 08, "Shared events and drawables"): none more per frame, and none missing is an error, not an abort.
#include <deque>
#include <atomic>
#include <tuple>
#include <map>
#include <cstdint>
#include <functional>
#include <cstdio>
#include <memory>
#include <string>
#include <thread>
#include <vector>

#include "jage/core/diagnostics.hpp"
#include "jage/platform/file.hpp"
#include "jage/platform/process.hpp"
#include "jage/rhi/rhi.hpp"
#include "../src/common/held_waits.hpp"
#include "jage/shaders/compiler.hpp"
#include "jage/test/gpu.hpp"
#include "jage/test/rhi.hpp"
#include "jage/test/test.hpp"
#include "flat_shader.hpp"

#if defined(__APPLE__)
#include <malloc/malloc.h>

#include "../src/metal/metal_faults.hpp"

extern "C" {
void* jage_test_metal_layer(void);
void jage_test_release_metal_layer(void* layer);
}
#endif

namespace r = jage::rhi;
using jage::rhi::testing::flat_shader;

#if defined(__APPLE__)
namespace {

// the address and thread sanitizers answer malloc themselves, so the default zone's block count is theirs (49,722 under ASan)
#if defined(__has_feature)
#if __has_feature(address_sanitizer) || __has_feature(thread_sanitizer)
constexpr bool kSanitizerAllocator = true;
#else
constexpr bool kSanitizerAllocator = false;
#endif
#else
constexpr bool kSanitizerAllocator = false;
#endif

r::DeviceDesc metal_desc() {
    r::DeviceDesc dd;
    dd.backend = r::Backend::Metal;
    dd.prefer_native = false;
    return dd;
}

std::string g_errors;
void collect_errors(const jage::core::Diagnostic& d, void*) {
    if (d.severity != jage::core::Severity::Error) return;
    g_errors += std::string(d.message) + "\n";
    std::printf("    [rhi] %.*s\n", static_cast<int>(d.message.size()), d.message.data());
}

}  // namespace
#endif

// Bug: acquire_image left the autoreleased drawable to its caller's thread, and the player's threads drain no pool: every frame of a window kept
// its drawable and the kernel shared event of it, 65535 of which is all a machine has. The frames run on a thread without a pool, as the player's do.
JAGE_TEST(timeline, thousands_of_presented_frames_keep_no_drawable_and_no_shared_event) {
#if defined(__APPLE__)
    // a hang that other work on the GPU caused fails its buffers: the frames run once more (jage/test/gpu.hpp)
    jage::test::expect_clean_gpu([&]() -> jage::test::GpuRun {
        jage::test::GpuRun run;
        std::unique_ptr<r::Device> dev = jage::test::create_native_device(metal_desc(), "Metal timeline");
        if (!dev) return run;
        void* layer = jage_test_metal_layer();
        r::SwapchainDesc sd;
        sd.surface.layer_or_hwnd = layer;
        sd.width = 64;
        sd.height = 64;
        sd.vsync_count = 0;
        const r::SwapchainHandle sc = dev->create_swapchain(sd);
        JAGE_CHECK(sc.valid());
        constexpr std::uint32_t kFrames = 3000, kInFlight = 8;
        r::TimelineObjects early, late;
        std::uint32_t presented = 0;
        std::thread frames([&] {
            r::CommandList* list = dev->create_command_list(r::QueueType::Graphics, "clear");
            for (std::uint32_t f = 1; f <= kFrames; ++f) {
                dev->begin_frame();
                const r::TextureHandle image = dev->acquire_image(sc);
                if (image.valid()) {
                    list->begin();
                    r::RenderPassDesc pass;
                    pass.name = "clear";
                    pass.color_count = 1;
                    pass.colors[0].texture = image;
                    list->begin_render_pass(pass);
                    list->end_render_pass();
                    list->end();
                    r::CommandList* const lists[] = {list};
                    (void)dev->submit(r::QueueType::Graphics, lists);
                    dev->present(sc);
                    ++presented;
                }
                dev->end_frame();
                if (f == kFrames / 4) early = dev->timeline_objects();
            }
            dev->wait_idle();
            late = dev->timeline_objects();
            dev->destroy_command_list(list);
        });
        frames.join();
        std::printf("    %u of %u frames presented: %u drawables alive after %u frames and %u after %u, %u and %u shared events of the device, %u and %u of the machine\n", presented, kFrames,
                    early.drawables, kFrames / 4, late.drawables, kFrames, early.shared_events, late.shared_events, early.system_shared_events, late.system_shared_events);
        JAGE_CHECK(presented >= kFrames - kFrames / 10);
        JAGE_CHECK(early.drawables <= kInFlight && late.drawables <= kInFlight);
        JAGE_CHECK(early.shared_events == 3 && late.shared_events == 3);
        run.errors = dev->gpu_errors();
        run.recovery = dev->gpu_recovery_errors();
        dev->destroy_swapchain(sc);
        dev.reset();
        jage_test_release_metal_layer(layer);
        return run;
    });
#else
    std::printf("    Metal only: skipped\n");
#endif
}

// The rendergraph records on job workers, which drain no pool: what ending a pass autoreleases must not stay there.
JAGE_TEST(timeline, labelled_passes_on_a_thread_without_a_pool_keep_no_memory) {
#if defined(__APPLE__)
    jage::test::expect_clean_gpu([&]() -> jage::test::GpuRun {
        jage::test::GpuRun run;
        std::unique_ptr<r::Device> dev = jage::test::create_native_device(metal_desc(), "Metal timeline");
        if (!dev) return run;
        r::TextureDesc td;
        td.width = td.height = 64;
        td.usage = r::TextureUsage::RenderTarget;
        const r::TextureHandle target = dev->create_texture(td, {});
        JAGE_CHECK(target.valid());
        constexpr int kFrames = 400, kWarm = 40, kPasses = 8;
        std::size_t warm = 0, late = 0;
        std::thread frames([&] {
            r::CommandList* list = dev->create_command_list(r::QueueType::Graphics, "passes");
            for (int f = 1; f <= kFrames; ++f) {
                dev->begin_frame();
                list->begin();
                for (int p = 0; p < kPasses; ++p) {
                    r::RenderPassDesc pass;
                    pass.name = "labelled render pass";
                    pass.color_count = 1;
                    pass.colors[0].texture = target;
                    list->begin_render_pass(pass);
                    list->end_render_pass();
                    r::ComputePassDesc compute;
                    compute.name = "labelled compute pass";
                    list->begin_compute_pass(compute);
                    list->end_compute_pass();
                }
                list->end();
                r::CommandList* const lists[] = {list};
                dev->wait(r::QueueType::Graphics, dev->submit(r::QueueType::Graphics, lists));
                dev->end_frame();
                if (f == kWarm) warm = mstats().chunks_used;
            }
            dev->wait_idle();
            late = mstats().chunks_used;
            dev->destroy_command_list(list);
        });
        frames.join();
        const long long grown = static_cast<long long>(late) - static_cast<long long>(warm);
        std::printf("    %lld malloc blocks more after %d frames of %d labelled render and compute passes\n", grown, kFrames - kWarm, kPasses);
        // a leak of one pass kind is a block a pass, 360 x 8 = 2880 (both kinds 5744); other threads under load add up to 751: bound 1440
        if (!kSanitizerAllocator) JAGE_CHECK(grown < (kFrames - kWarm) * kPasses / 2);
        run.errors = dev->gpu_errors();
        run.recovery = dev->gpu_recovery_errors();
        dev->destroy(target);
        dev.reset();
        return run;
    });
#else
    std::printf("    Metal only: skipped\n");
#endif
}

// Bug: with the kernel's shared events used up, newSharedEvent returned nil and the first submit sent it to Metal, which threw and aborted the process.
JAGE_TEST(timeline, a_device_without_a_shared_event_is_refused_with_the_reason) {
#if defined(__APPLE__)
    if (!jage::test::require_native_backend("Metal shared-event refusal", r::Backend::Metal)) return;
    g_errors.clear();
    jage::core::set_diagnostic_sink(&collect_errors, nullptr);
    r::metal_faults::fail_shared_events(1);
    std::unique_ptr<r::Device> dev = r::create_device(metal_desc());
    r::metal_faults::fail_shared_events(0);
    jage::test::install_sink();
    JAGE_CHECK(dev == nullptr);
    JAGE_CHECK(g_errors.find("no shared event") != std::string::npos);
#else
    std::printf("    Metal only: skipped\n");
#endif
}

// A queue that gives no command buffer: the submit counts a GPU failure and returns a value a wait still reaches.
JAGE_TEST(timeline, a_submit_without_a_command_buffer_counts_a_failure_and_waits_return) {
#if defined(__APPLE__)
    std::unique_ptr<r::Device> dev = jage::test::create_native_device(metal_desc(), "Metal timeline");
    if (!dev) return;
    const std::uint64_t before = dev->submit(r::QueueType::Graphics, {});
    g_errors.clear();
    jage::core::set_diagnostic_sink(&collect_errors, nullptr);
    r::metal_faults::fail_submit_buffers(1);
    const std::uint64_t refused = dev->submit(r::QueueType::Graphics, {});
    dev->wait(r::QueueType::Graphics, refused);
    dev->wait_idle();
    JAGE_CHECK(refused == before && dev->gpu_errors() == 1);
    // the cross-queue wait is the other buffer a submit asks for: without it the lists still run and signal
    dev->queue_wait(r::QueueType::Compute, r::QueueType::Graphics, before);
    r::metal_faults::fail_submit_buffers(1);
    const std::uint64_t unordered = dev->submit(r::QueueType::Compute, {});
    dev->wait(r::QueueType::Compute, unordered);
    dev->wait_idle();
    r::metal_faults::fail_submit_buffers(0);
    jage::test::install_sink();
    JAGE_CHECK(unordered == 1 && dev->gpu_errors() == 2);
    JAGE_CHECK(g_errors.find("nothing was submitted") != std::string::npos && g_errors.find("without the wait for another queue") != std::string::npos);
    const std::uint64_t after = dev->submit(r::QueueType::Graphics, {});
    dev->wait(r::QueueType::Graphics, after);
    JAGE_CHECK(after == before + 1 && dev->completed_value(r::QueueType::Graphics) == after);
#else
    std::printf("    Metal only: skipped\n");
#endif
}

// The loader's replay: a list's shaders and then its pipelines made across threads, as many as on one thread.
JAGE_TEST(timeline, a_pipeline_list_replays_its_shaders_and_pipelines_across_threads) {
#if defined(__APPLE__)
    std::unique_ptr<r::Device> dev = jage::test::create_native_device(metal_desc(), "Metal timeline");
    if (!dev) return;
    const jage::test::TempDir cache_tmp_1("rhi-replay", false);
    const std::string& cache = cache_tmp_1.path();
    const std::string saved = jage::shaders::cache_directory();
    jage::shaders::set_cache_directory(cache);
    r::record_pipelines(true);
    std::vector<r::ShaderBinding> vb, fb;
    std::unique_ptr<r::ShaderObject> vs = flat_shader(*dev, jage::shaders::Target::Metal, "vsMain", r::ShaderStage::Vertex, vb), fs = flat_shader(*dev, jage::shaders::Target::Metal, "fsMain", r::ShaderStage::Fragment, fb);
    JAGE_CHECK(vs != nullptr && fs != nullptr);
    const r::Format formats[] = {r::Format::RGBA8Unorm, r::Format::BGRA8Unorm, r::Format::RGBA16Float, r::Format::RGBA8Srgb};
    const r::VertexAttribute attribute{0, r::VertexFormat::Float3, 0, 0, "POSITION", 0};
    const r::VertexBufferLayout layout{12, false, false};
    for (const r::Format f : formats)
        for (const bool blended : {false, true}) {
            r::GraphicsPipelineDesc pd;
            pd.vertex = vs.get();
            pd.fragment = fs.get();
            pd.attributes = std::span<const r::VertexAttribute>(&attribute, 1);
            pd.vertex_buffers = std::span<const r::VertexBufferLayout>(&layout, 1);
            pd.color_formats[0] = f;
            pd.blend[0].enabled = blended;
            pd.name = "replayed";
            const r::PipelineHandle p = dev->create_graphics_pipeline(pd);
            JAGE_CHECK(p.valid());
            dev->destroy(p);
        }
    r::record_pipelines(false);
    const std::vector<std::uint8_t> list = r::recorded_pipelines();
    std::atomic<int> calls{0};
    const r::ParallelFor four_threads = [&calls](std::size_t count, const std::function<void(std::size_t)>& body) {
        ++calls;
        std::atomic<std::size_t> next{0};
        std::vector<std::thread> threads;
        for (int t = 0; t < 4; ++t) threads.emplace_back([&] { for (std::size_t i = next++; i < count; i = next++) body(i); });
        for (std::thread& t : threads) t.join();
    };
    std::unique_ptr<r::Device> other = jage::test::create_native_device(metal_desc(), "Metal pipeline replay");
    if (!other) return;
    const std::size_t parallel = r::replay_pipelines(*other, list, nullptr, four_threads), serial = r::replay_pipelines(*other, list);
    std::printf("    %zu listed, %zu made across four threads, %zu on one\n", r::pipeline_list_size(list), parallel, serial);
    JAGE_CHECK(r::pipeline_list_size(list) >= 8 && parallel == r::pipeline_list_size(list) && serial == parallel && calls.load() == 2);
    vs.reset();
    fs.reset();
    other->wait_idle();
    dev->wait_idle();
    jage::shaders::set_cache_directory(saved);
    (void)jage::platform::remove_directory(cache);
#else
    std::printf("    Metal only: skipped\n");
#endif
}

// An Android build's list: each shader under its key and bindings of the other target, a pipeline with a shader of no such entry left out.
JAGE_TEST(timeline, a_retargeted_pipeline_list_names_each_shader_by_its_other_key) {
#if defined(__APPLE__)
    std::unique_ptr<r::Device> dev = jage::test::create_native_device(metal_desc(), "Metal timeline");
    if (!dev) return;
    r::record_pipelines(true);
    std::vector<r::ShaderBinding> vb, fb;
    std::unique_ptr<r::ShaderObject> vs = flat_shader(*dev, jage::shaders::Target::Metal, "vsMain", r::ShaderStage::Vertex, vb), fs = flat_shader(*dev, jage::shaders::Target::Metal, "fsMain", r::ShaderStage::Fragment, fb);
    JAGE_CHECK(vs != nullptr && fs != nullptr);
    const r::VertexAttribute attribute{0, r::VertexFormat::Float3, 0, 0, "POSITION", 0};
    const r::VertexBufferLayout layout{12, false, false};
    for (const r::Format f : {r::Format::RGBA8Unorm, r::Format::RGBA16Float}) {
        r::GraphicsPipelineDesc pd;
        pd.vertex = vs.get();
        pd.fragment = fs.get();
        pd.attributes = std::span<const r::VertexAttribute>(&attribute, 1);
        pd.vertex_buffers = std::span<const r::VertexBufferLayout>(&layout, 1);
        pd.color_formats[0] = f;
        pd.name = "retargeted";
        const r::PipelineHandle p = dev->create_graphics_pipeline(pd);
        JAGE_CHECK(p.valid());
        dev->destroy(p);
    }
    r::record_pipelines(false);
    const std::vector<std::uint8_t> list = r::recorded_pipelines();
    // each stage's key on both targets, and its SPIR-V bindings
    std::map<std::uint64_t, r::RetargetedShader> spirv, same;
    for (const auto& [entry, stage, bindings] : {std::tuple{"vsMain", jage::shaders::Stage::Vertex, &vb}, std::tuple{"fsMain", jage::shaders::Stage::Fragment, &fb}}) {
        jage::shaders::CompileRequest req;
        req.source_path = jage::platform::join(jage::platform::join(jage::shaders::engine_library_path(), "rhi"), "flat.slang");
        req.search_paths.push_back(jage::platform::join(jage::shaders::engine_library_path(), "rhi"));
        req.entry = entry;
        req.stage = stage;
        req.target = jage::shaders::Target::Metal;
        const std::uint64_t metal = jage::shaders::compile(req).key;
        req.target = jage::shaders::Target::Spirv;
        const jage::shaders::CompileResult v = jage::shaders::compile(req);
        JAGE_CHECK(v.ok && v.key != metal);
        r::RetargetedShader& s = spirv[metal];
        s.key = v.key;
        for (const jage::shaders::Binding& b : v.bindings) s.bindings.push_back({b.name, b.kind == jage::shaders::BindingKind::PushConstant ? r::BindingKind::PushConstants : r::BindingKind::ConstantBuffer, b.set, b.slot, b.size, b.writable});
        r::RetargetedShader& t = same[metal];
        t.key = metal;
        for (const r::ShaderBinding& b : *bindings) t.bindings.push_back({std::string(b.name), b.kind, b.set, b.slot, b.size, b.writable});
    }
    const auto in = [](const std::map<std::uint64_t, r::RetargetedShader>& m) { return [&m](std::uint64_t k) { const auto it = m.find(k); return it != m.end() ? &it->second : nullptr; }; };
    // the recorder keeps what earlier cases of the process made: the flat stages' part of the list, each under its own key
    const std::vector<std::uint8_t> flat = r::retarget_pipeline_list(list, in(same));
    JAGE_CHECK(r::pipeline_list_size(flat) >= 2 && r::retarget_pipeline_list(flat, in(same)) == flat);
    const std::vector<std::uint8_t> retargeted = r::retarget_pipeline_list(flat, in(spirv));
    JAGE_CHECK(r::pipeline_list_size(retargeted) == r::pipeline_list_size(flat) && retargeted != flat);
    // a stage without an entry on the other target: its pipelines are left out
    std::map<std::uint64_t, r::RetargetedShader> vertex_only = spirv;
    vertex_only.erase(std::prev(vertex_only.end()));
    JAGE_CHECK(r::pipeline_list_size(r::retarget_pipeline_list(flat, in(vertex_only))) == 0);
    vs.reset();
    fs.reset();
    dev->wait_idle();
#else
    std::printf("    Metal only: skipped\n");
#endif
}

// A damaged Metal library is refused naming the shader and its key; a whole one loads without a compile.
JAGE_TEST(timeline, a_damaged_metal_library_names_its_shader_and_a_whole_one_loads) {
#if defined(__APPLE__)
    std::unique_ptr<r::Device> dev = jage::test::create_native_device(metal_desc(), "Metal timeline");
    if (!dev) return;
    std::vector<std::uint8_t> whole;
    jage::platform::ProcessResult found;
    const std::string_view find[] = {"-f", "metal"};
    JAGE_CHECK(jage::platform::run_process(jage::platform::ProgramClass::Toolchain, "/usr/bin/xcrun", find, found) && found.exit_code == 0);
    std::vector<r::ShaderBinding> bindings;
    std::vector<std::uint8_t> source;
    JAGE_CHECK(flat_shader(*dev, jage::shaders::Target::Metal, "fsMain", r::ShaderStage::Fragment, bindings, &source) != nullptr);
    const jage::test::TempDir dir_tmp_2("rhi-metallib", false);
    const std::string& dir = dir_tmp_2.path();
    JAGE_CHECK(jage::platform::create_directories(dir) && jage::platform::write_file(jage::platform::join(dir, "f.metal"), source));
    std::vector<std::string> args = r::metal_compile_arguments("15.0");
    args.insert(args.end(), {jage::platform::join(dir, "f.metal"), "-o", jage::platform::join(dir, "f.metallib")});
    const std::vector<std::string_view> views(args.begin(), args.end());
    jage::platform::ProcessResult pr;
    JAGE_CHECK(jage::platform::run_process(jage::platform::ProgramClass::Engine, found.stdout_text.substr(0, found.stdout_text.find('\n')), views, pr) && pr.exit_code == 0);
    JAGE_CHECK(jage::platform::read_file(jage::platform::join(dir, "f.metallib"), whole) && r::is_metal_library(whole));
    (void)jage::platform::remove_directory(dir);
    auto make = [&](std::span<const std::uint8_t> code) {
        r::ShaderDesc sd;
        sd.stage = r::ShaderStage::Fragment;
        sd.code = code;
        sd.entry = "fsMain";
        sd.bindings = bindings;
        sd.code_hash = 0x00c0ffee00c0ffeeull;
        sd.name = "flat.slang";
        return dev->create_shader(sd);
    };
    const r::CompileStats before = r::compile_stats();
    JAGE_CHECK(make(whole) != nullptr);
    const r::CompileStats after = r::compile_stats();
    JAGE_CHECK(after.shaders_from_library == before.shaders_from_library + 1 && after.shaders_from_source == before.shaders_from_source);
    std::vector<std::uint8_t> truncated(whole.begin(), whole.begin() + static_cast<std::ptrdiff_t>(whole.size() / 2));
    JAGE_CHECK(!r::is_metal_library(truncated) && r::has_metal_library_magic(truncated));
    g_errors.clear();
    jage::core::set_diagnostic_sink(&collect_errors, nullptr);
    const bool refused = make(truncated) == nullptr;
    jage::test::install_sink();
    JAGE_CHECK(refused && g_errors.find("the Metal library of the shader flat.slang fsMain (key 00c0ffee00c0ffee) is damaged") != std::string::npos);
#else
    std::printf("    Metal only: skipped\n");
#endif
}

// Bug: a barrier's resource use waited for a pass, and a list with none (texture uploads) kept every texture it uploaded alive.
JAGE_TEST(timeline, a_list_without_a_pass_holds_no_texture_it_uploaded) {
#if defined(__APPLE__)
    {
        std::unique_ptr<r::Device> dev = jage::test::create_native_device(metal_desc(), "Metal upload memory");
        if (!dev) return;
        r::CommandList* cl = dev->create_command_list(r::QueueType::Graphics, "uploads");
        const std::vector<std::uint8_t> pixels(std::size_t{1024} * 1024 * 4, 7);
        std::uint64_t warm = 0;
        constexpr int kWarm = 16, kTextures = 160;
        for (int i = 0; i < kTextures; ++i) {
            dev->begin_frame();
            r::TextureDesc td;
            td.width = td.height = 1024;
            td.usage = r::TextureUsage::Sampled | r::TextureUsage::Bindless;
            const r::TextureHandle t = dev->create_texture(td, {});
            r::BufferDesc bd;
            bd.size = pixels.size();
            bd.memory = r::MemoryKind::Upload;
            bd.usage = r::BufferUsage::CopySource;
            const r::BufferHandle b = dev->create_buffer(bd, pixels);
            cl->begin();
            const r::TextureBarrier to_copy[] = {{t, r::ResourceState::Common, r::ResourceState::CopyDest}};
            cl->barrier(to_copy, {});
            cl->copy_buffer_to_texture(b, 0, 4096, t, r::TextureRegion{});
            const r::TextureBarrier to_read[] = {{t, r::ResourceState::CopyDest, r::ResourceState::ShaderRead}};
            cl->barrier(to_read, {});
            cl->end();
            r::CommandList* lists[] = {cl};
            dev->wait(r::QueueType::Graphics, dev->submit(r::QueueType::Graphics, lists));
            dev->destroy(b);
            dev->destroy(t);
            dev->end_frame();
            if (i == kWarm) warm = jage::platform::resident_bytes();
        }
        dev->wait_idle();
        for (std::uint32_t f = 0; f <= dev->frames_in_flight(); ++f) { dev->begin_frame(); dev->end_frame(); }
        const std::uint64_t grown = jage::platform::resident_bytes() > warm ? jage::platform::resident_bytes() - warm : 0;
        std::printf("    %llu MiB more after %d textures of 4 MiB\n", static_cast<unsigned long long>(grown >> 20), kTextures - kWarm);
        JAGE_CHECK(grown < (std::uint64_t{96} << 20));
        dev->destroy_command_list(cl);
    }
#else
    std::printf("    Metal only: skipped\n");
#endif
}

namespace {
std::int64_t g_now = 0;
}  // namespace

// Metal ends a wait after five seconds on the GPU: behind a slow buffer it goes out when that buffer ended, on a quick device when it is scheduled.
JAGE_TEST(timeline, a_wait_behind_a_slow_buffer_goes_out_when_that_buffer_ended) {
    constexpr std::int64_t kMs = 1'000'000;
    g_now = 0;
    int commits = 0;
    jage::rhi::HeldWaits waits([]() -> std::int64_t { return g_now; });
    std::uint64_t value = 0;
    const auto quick_buffer = [&] { waits.sent(0, ++value); waits.scheduled(0, value); g_now += 5 * kMs; waits.ended(0, value); };
    const auto wait_for_next = [&] { waits.sent(0, ++value); waits.hold(0, value, [&] { ++commits; }); };
    wait_for_next();  // a new device's first frames are its heaviest
    waits.scheduled(0, value);
    JAGE_CHECK(commits == 0 && waits.held() == 1);
    waits.ended(0, value);
    JAGE_CHECK(commits == 1 && waits.held() == 0);
    for (std::uint32_t i = 0; i < jage::rhi::HeldWaits::kQuickSignals; ++i) quick_buffer();
    wait_for_next();
    JAGE_CHECK(commits == 1);
    waits.scheduled(0, value);
    JAGE_CHECK(commits == 2);
    // the buffer before it takes six seconds: the wait behind stays off the GPU until it ended
    wait_for_next();
    g_now += 6000 * kMs;
    waits.scheduled(0, value);
    JAGE_CHECK(commits == 2);
    waits.ended(0, value);
    JAGE_CHECK(commits == 3);
    quick_buffer();
    wait_for_next();
    waits.scheduled(0, value);
    JAGE_CHECK(commits == 3);
    waits.ended(0, ~std::uint64_t{0});
    waits.hold(0, value, [&] { ++commits; });  // for a value that ended already
    JAGE_CHECK(commits == 5 && waits.held() == 0);
}
