#include <algorithm>
#include <atomic>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <functional>
#include <string>
#include <map>
#include <memory>
#include <new>
#include <set>
#include <span>
#include <thread>
#include <utility>
#include <vector>

#include "block_upload.hpp"
#include "common/block_allocator.hpp"
#include "common/crash_markers.hpp"
#include "common/device_base.hpp"
#include "flat_shader.hpp"
#include "jage/core/diagnostics.hpp"
#include "jage/core/json.hpp"
#include "jage/core/profiler.hpp"
#include "jage/platform/adapter.hpp"
#include "jage/platform/file.hpp"
#include "jage/platform/process.hpp"
#include "jage/platform/thread.hpp"
#include "jage/platform/time.hpp"
#include "jage/rhi/device_class.hpp"
#include "jage/rhi/gpu_runs.hpp"
#include "jage/rhi/pipeline_recording.hpp"
#include "jage/rhi/rhi.hpp"
#include "jage/rhi/shader_code.hpp"
#include "jage/shaders/compiler.hpp"
#include "jage/test/gpu.hpp"
#include "jage/test/rhi.hpp"
#include "jage/test/test.hpp"
#include "jage/test/timing.hpp"

namespace r = jage::rhi;
namespace p = jage::platform;

// The Linux thread sanitizer's runtime defines these operators too: that build leaves the allocation count out.
#if defined(__linux__) && defined(__has_feature)
#if __has_feature(thread_sanitizer)
#define JAGE_RHI_TESTS_NO_NEW_HOOK 1
#endif
#endif
#if !defined(JAGE_RHI_TESTS_NO_NEW_HOOK)
namespace {
constinit thread_local bool g_count_news = false;
constinit thread_local std::uint64_t g_news = 0;
}  // namespace

void* operator new(std::size_t size) {
    if (g_count_news) ++g_news;
    if (void* p = std::malloc(size != 0 ? size : 1)) return p;
    std::abort();
}
void* operator new(std::size_t size, const std::nothrow_t&) noexcept {
    if (g_count_news) ++g_news;
    return std::malloc(size != 0 ? size : 1);
}
void operator delete(void* p) noexcept { std::free(p); }
void operator delete(void* p, std::size_t) noexcept { std::free(p); }
void operator delete(void* p, const std::nothrow_t&) noexcept { std::free(p); }
#endif

namespace {
std::unique_ptr<r::Device> null_device(bool validation = true) {
    r::DeviceDesc d;
    d.backend = r::Backend::Null;
    d.prefer_native = false;
    d.validation = validation;
    d.frames_in_flight = 2;
    return r::create_device(d);
}
}  // namespace

// Asynchronous read-back (manual 08, "Read-back"): a device that reads at once hands a ready ticket, a case runs as start and finish
JAGE_TEST(null, a_readback_ticket_is_ready_at_once_and_a_case_runs_in_two_halves) {
    r::DeviceDesc dd;
    dd.backend = r::Backend::Null;
    dd.prefer_native = false;
    const std::unique_ptr<r::Device> dev = r::create_device(dd);
    JAGE_CHECK(dev != nullptr);
    if (dev == nullptr) return;
    r::BufferDesc bd;
    bd.size = 64;
    bd.memory = r::MemoryKind::Readback;
    bd.usage = r::BufferUsage::CopyDest;
    const r::BufferHandle b = dev->create_buffer(bd);
    const r::ReadbackTicket t = dev->request_readback(b);
    JAGE_CHECK(t.valid() && dev->readback_ready(t) && dev->map(b) != nullptr);
    JAGE_CHECK(!dev->readback_ready(r::ReadbackTicket{}));
    dev->destroy(b);
    {
        jage::test::ValidationMessagesExpected expected;
        JAGE_CHECK(!dev->request_readback(b).valid());
    }
    const r::ReferenceCase& clear = r::reference_cases()[0];
    r::ReferenceRun run;
    std::string error;
    std::vector<std::uint8_t> halves, whole;
    JAGE_CHECK(r::start_reference(*dev, clear, run, error) && run.readback.valid() && dev->readback_ready(run.ticket));
    JAGE_CHECK(r::finish_reference(*dev, run, halves, error) && !run.readback.valid());
    JAGE_CHECK(r::render_reference(*dev, clear, whole, error) && halves == whole && halves.size() == std::size_t{clear.width} * clear.height * 4);
}

// The WGSL the web page of rhi.reference_webgpu carries (manual 08, "WebGPU device"): one cached entry per request, under the key today's sources give
JAGE_TEST(webgpu_shaders, the_page_cache_holds_each_request_under_its_current_key) {
    std::string dir;
    JAGE_CHECK(p::get_env("JAGE_RHI_WEB_DIR", dir));
    std::vector<std::uint8_t> text;
    JAGE_CHECK(p::read_file(p::join(dir, "requests.txt"), text));
    std::string_view rest(reinterpret_cast<const char*>(text.data()), text.size());
    std::size_t requests = 0;
    std::vector<std::string> wanted;
    while (!rest.empty()) {
        const std::size_t nl = rest.find('\n');
        const std::string_view line = rest.substr(0, nl);
        rest = nl == std::string_view::npos ? std::string_view{} : rest.substr(nl + 1);
        if (line.empty()) continue;
        jage::shaders::CompileRequest req;
        JAGE_CHECK(jage::shaders::parse_request_line(line, req));
        jage::shaders::KeyInputs inputs;
        std::string error;
        JAGE_CHECK(jage::shaders::key_inputs(req, inputs, error));
        char name[32];
        std::snprintf(name, sizeof name, "%016llx.bin", static_cast<unsigned long long>(inputs.key));
        wanted.emplace_back(name);
        const bool held = p::exists(p::join(p::join(dir, "shaders"), name));
        if (!held) std::printf("    %s %s has no %s: jage shader-precompile engine/rhi/tests/web/requests.txt --cache engine/rhi/tests/web/shaders\n", req.source_path.c_str(), req.entry.c_str(), name);
        JAGE_CHECK(held);
        ++requests;
    }
    JAGE_CHECK(requests == 5);
    // an entry no request names is a stale one
    std::vector<p::FileInfo> files;
    JAGE_CHECK(p::list_directory(p::join(dir, "shaders"), files));
    for (const p::FileInfo& f : files) {
        const bool named = std::find(wanted.begin(), wanted.end(), f.name) != wanted.end();
        if (!named) std::printf("    shaders/%s is no request's: remove it\n", f.name.c_str());
        JAGE_CHECK(named);
    }
}

JAGE_TEST(null, handles_generations_and_deferred_destruction) {
    auto dev = null_device();
    JAGE_CHECK(dev != nullptr && dev->capabilities().backend == r::Backend::Null);
    r::BufferDesc bd;
    bd.size = 256;
    bd.usage = r::BufferUsage::Storage | r::BufferUsage::Bindless;
    bd.memory = r::MemoryKind::Upload;
    const r::BufferHandle b = dev->create_buffer(bd);
    JAGE_CHECK(b.valid() && dev->alive(b) && dev->buffer_size(b) == 256 && dev->bindless_index(b) == 0);
    const r::BufferHandle b2 = dev->create_buffer(bd);
    JAGE_CHECK(dev->bindless_index(b2) == 1);
    dev->begin_frame();
    dev->destroy(b);
    JAGE_CHECK(!dev->alive(b));  // dead to the API at once, the slot stays reserved
    dev->end_frame();
    r::BufferHandle b3 = dev->create_buffer(bd);
    JAGE_CHECK(b3.index != b.index);  // not recycled before the fence
    dev->begin_frame(); dev->end_frame();
    dev->begin_frame(); dev->end_frame();
    dev->begin_frame();
    const r::BufferHandle b4 = dev->create_buffer(bd);
    JAGE_CHECK(b4.index == b.index && b4.generation != b.generation && !dev->alive(b) && dev->alive(b4));
    JAGE_CHECK(dev->bindless_index(b4) == 0);  // the bindless index came back too
    dev->end_frame();
    JAGE_CHECK(dev->frame_index() == 4);
}

namespace {
// Textures with one-letter names from a string the caller reuses: each record's name reads back after the creates that follow.
void short_texture_names_read_back(r::Device& dev) {
    std::vector<r::TextureHandle> made;
    std::string name;
    for (char c = 'a'; c <= 'h'; ++c) {
        name.assign(1, c);
        r::TextureDesc td;
        td.width = td.height = 4;
        td.name = name;
        made.push_back(dev.create_texture(td));
        JAGE_CHECK(made.back().valid());
    }
    name.assign(1, 'z');
    for (std::size_t i = 0; i < made.size(); ++i) JAGE_CHECK(dev.texture_desc(made[i]).name == std::string(1, static_cast<char>('a' + i)));
    for (const r::TextureHandle t : made) dev.destroy(t);
}
}  // namespace

// What the crash report reads from a stopped list (src/common/crash_markers.hpp): 0 is work, 1 opens a marker, 2 closes one.
JAGE_TEST(null, the_markers_around_a_stopped_operation_are_named_and_those_after_it) {
    namespace rh = jage::rhi;
    using Names = std::vector<std::pair<std::uint32_t, std::string>>;
    // pass( wall(draw) door(draw draw) ) sky(draw)
    const std::vector<std::uint32_t> ops{1, 1, 0, 2, 1, 0, 0, 2, 2, 1, 0, 2};
    const Names names{{0, "forward"}, {1, "wall"}, {4, "door"}, {9, "sky"}};
    const auto at = [&](std::uint32_t stopped, std::size_t most = 7) { return rh::open_markers(rh::RecordedList{ops, static_cast<std::uint32_t>(ops.size()), names}, stopped, most); };
    JAGE_CHECK(at(2).at == "wall, in forward" && at(2).after == std::vector<std::string>({"door", "sky"}));
    JAGE_CHECK(at(6).at == "door, in forward" && at(6).after == std::vector<std::string>{"sky"});  // wall closed before the stop
    JAGE_CHECK(at(4).at == "door, in forward" && at(4).after == std::vector<std::string>{"sky"});  // the stop opens the marker itself
    JAGE_CHECK(at(8).at == "forward" && at(10).at == "sky" && at(10).after.empty());
    JAGE_CHECK(at(2, 1).after == std::vector<std::string>{"door"} && at(2, 0).after.empty() && at(2, 0).at == "wall, in forward");
    JAGE_CHECK(at(12).at.empty() && at(12).after.empty());  // a list that completed
    // no names at all, and one marker without one
    const rh::StoppedIn bare = rh::open_markers(rh::RecordedList{ops, static_cast<std::uint32_t>(ops.size()), {}}, 2, 7);
    JAGE_CHECK(bare.at.empty() && bare.after.empty());
    const Names some{{0, "forward"}, {9, "sky"}};
    const rh::StoppedIn partly = rh::open_markers(rh::RecordedList{ops, static_cast<std::uint32_t>(ops.size()), some}, 2, 7);
    JAGE_CHECK(partly.at == "forward" && partly.after == std::vector<std::string>{"sky"});
    // a list of 15 operations that keeps the last 12: operation n at n % 12
    std::vector<std::uint32_t> ring(12);
    for (std::uint32_t n = 3; n < 15; ++n) ring[n % 12] = ops[n - 3];
    const Names later{{0, "lost"}, {3, "forward"}, {4, "wall"}, {7, "door"}, {12, "sky"}};
    const rh::StoppedIn kept = rh::open_markers(rh::RecordedList{ring, 15, later}, 5, 7);
    JAGE_CHECK(kept.at == "wall, in forward" && kept.after == std::vector<std::string>({"door", "sky"}));
    const rh::StoppedIn lost = rh::open_markers(rh::RecordedList{ring, 15, later}, 1, 7);
    JAGE_CHECK(lost.at.empty() && lost.after.empty());
}

JAGE_TEST(null, a_page_fault_without_an_address_is_said) {
    namespace rh = jage::rhi;
    using Lines = std::vector<std::string>;
    JAGE_CHECK(rh::card_end_lines(rh::CardEnd::Hung, 0) == Lines{"the card hung"});
    JAGE_CHECK(rh::card_end_lines(rh::CardEnd::Fault, 0) == Lines{"the card faulted, not on a page"});
    JAGE_CHECK(rh::card_end_lines(rh::CardEnd::PageFault, 0) == Lines({"the card faulted on a page it may not read or write", "page fault without an address: the driver gave none"}));
    JAGE_CHECK(rh::card_end_lines(rh::CardEnd::PageFault, 0x12340000).back() == "page fault at 0x0000000012340000");
    JAGE_CHECK(rh::card_end_lines(rh::CardEnd::Untold, 0x10).front() == "page fault at 0x0000000000000010" && rh::card_end_lines(rh::CardEnd::Untold, 0).size() == 1);
}

JAGE_TEST(null, a_short_texture_name_reads_back_from_its_record) {
    auto dev = null_device();
    JAGE_CHECK(dev != nullptr);
    short_texture_names_read_back(*dev);
}

JAGE_TEST(reference, a_short_texture_name_reads_back_from_its_record) {
    r::DeviceDesc dd;
    dd.validation = true;
    std::unique_ptr<r::Device> dev = jage::test::create_native_device(dd, "native short texture names");
    if (!dev) return;
    std::printf("    backend %s\n", std::string(r::backend_name(dev->capabilities().backend)).c_str());
    short_texture_names_read_back(*dev);
}

// A warm frame that destroys an object allocates nothing in the deferred queue: the frames' lists and the release list keep their capacity.
JAGE_TEST(null, a_warm_frame_with_a_deferred_destroy_allocates_nothing) {
#if defined(JAGE_RHI_TESTS_NO_NEW_HOOK)
    std::printf("    no allocation count in this build: skipped\n");
#else
    auto dev = null_device();
    const r::SamplerDesc sd;
    constexpr int kWarm = 8, kFrames = 300;
    for (int f = 0; f < kWarm + kFrames; ++f) {
        g_count_news = f >= kWarm;
        dev->begin_frame();
        dev->destroy(dev->create_sampler(sd));
        dev->end_frame();
        g_count_news = false;
    }
    std::printf("    %llu allocations in %d warm frames that each destroy a sampler\n", static_cast<unsigned long long>(g_news), kFrames);
    JAGE_CHECK(g_news == 0 && dev->frame_stats().deferred_destroys == static_cast<std::uint64_t>(kWarm + kFrames));
#endif
}

// reclaim_deferred frees completed deferred destroys between frames without opening a frame.
JAGE_TEST(null, reclaim_deferred_releases_completed_frames_without_opening_a_frame) {
    auto dev = null_device();
    r::TextureDesc td;
    td.width = 16; td.height = 16;
    td.format = r::Format::RGBA8Unorm;
    td.usage = r::TextureUsage::Sampled | r::TextureUsage::Bindless;
    dev->begin_frame();
    const r::TextureHandle t1 = dev->create_texture(td);
    const std::uint32_t idx1 = dev->bindless_index(t1);
    dev->destroy(t1);
    // Inside an open frame reclaim_deferred is a no-op.
    dev->reclaim_deferred();
    dev->end_frame();
    const std::uint64_t frame_after = dev->frame_index();
    const r::TextureHandle t2 = dev->create_texture(td);
    JAGE_CHECK(dev->bindless_index(t2) != idx1);
    dev->reclaim_deferred();
    JAGE_CHECK(dev->frame_index() == frame_after);
    const r::TextureHandle t3 = dev->create_texture(td);
    JAGE_CHECK(dev->bindless_index(t3) == idx1);
    // destroyed after the last frame: released without a further one
    const std::uint32_t idx2 = dev->bindless_index(t2);
    dev->destroy(t2);
    dev->destroy(t3);
    dev->reclaim_deferred();
    dev->reclaim_deferred();
    const r::TextureHandle t4 = dev->create_texture(td);
    JAGE_CHECK(dev->bindless_index(t4) == idx1 || dev->bindless_index(t4) == idx2);
    JAGE_CHECK(dev->frame_index() == frame_after);
    dev->destroy(t4);
}

// A sample count the device lacks takes the next one up, else the largest below: a Mali GPU's 1, 4 and 8 have no 2.
JAGE_TEST(null, a_sample_count_the_device_lacks_takes_the_next_one_it_has) {
    r::Capabilities mali;
    mali.sample_counts = 1u | 4u | 8u;
    JAGE_CHECK(r::supported_samples(mali, 2) == 4 && r::supported_samples(mali, 4) == 4 && r::supported_samples(mali, 1) == 1);
    JAGE_CHECK(r::supported_samples(mali, 16) == 8 && r::supported_samples(mali, 0) == 1);
    r::Capabilities two;
    two.sample_counts = 1u | 2u;
    JAGE_CHECK(r::supported_samples(two, 4) == 2 && r::supported_samples(two, 8) == 2);
    JAGE_CHECK(r::supported_samples(r::Capabilities{}, 2) == 2);
}

// The swapchain plan of a phone's surface: the transform, the turned size, no size, the image count.
JAGE_TEST(null, a_swapchain_plan_turns_sizes_and_counts_as_the_surface_allows) {
    r::SurfaceState phone;
    phone.width = 1080;
    phone.height = 2400;
    phone.max_width = phone.max_height = 4096;
    phone.min_images = 3;
    phone.transforms = 0xFu;
    struct Case { const char* what; std::uint32_t width, height, current, transforms, max_w, max_h; bool pre_rotate; std::uint32_t transform, turns, out_w, out_h; };
    const Case cases[] = {
        {"upright", 1080, 2400, 0, 0xF, 4096, 4096, true, 0, 0, 1080, 2400},
        {"turned a quarter: drawn turned into the panel's size", 2400, 1080, 1, 0xF, 4096, 4096, true, 1, 1, 1080, 2400},
        {"turned half: the size stays", 1080, 2400, 2, 0xF, 4096, 4096, true, 2, 2, 1080, 2400},
        {"turned, the compositor turns", 2400, 1080, 1, 0xF, 4096, 4096, false, 0, 0, 2400, 1080},
        {"turned, the turned size above the maximum", 2400, 1080, 3, 0xF, 2400, 1080, true, 0, 0, 2400, 1080},
        {"turned, no identity to fall back to", 2400, 1080, 1, 0x2, 4096, 4096, false, 1, 1, 1080, 2400},
        {"mirrored with identity", 1080, 2400, r::kMirroredTransform, 0xF, 4096, 4096, true, 0, 0, 1080, 2400},
        {"mirrored without identity", 1080, 2400, r::kMirroredTransform, 0x0, 4096, 4096, true, r::kMirroredTransform, 0, 1080, 2400},
        {"no window yet", 0, 0, 0, 0xF, 4096, 4096, true, 0, 0, 0, 0},
        {"the swapchain decides, asked 640x360", 0xFFFFFFFFu, 0xFFFFFFFFu, 0, 0xF, 4096, 4096, true, 0, 0, 640, 360},
    };
    for (const Case& c : cases) {
        r::SurfaceState s = phone;
        s.width = c.width;
        s.height = c.height;
        s.current = c.current;
        s.transforms = c.transforms;
        s.max_width = c.max_w;
        s.max_height = c.max_h;
        const r::SwapchainPlan p = r::plan_swapchain(s, 640, 360, 2, c.pre_rotate);
        const bool ok = p.transform == c.transform && p.turns == c.turns && p.width == c.out_w && p.height == c.out_h && p.images == 3;
        if (!ok) std::printf("    %s: transform %u turns %u %ux%u images %u\n", c.what, p.transform, p.turns, p.width, p.height, p.images);
        JAGE_CHECK(ok);
    }
    r::SurfaceState hidden = phone;
    hidden.width = hidden.height = 0xFFFFFFFFu;
    JAGE_CHECK(r::plan_swapchain(hidden, 0, 0, 3, true).width == 0);
    r::SurfaceState capped = phone;
    capped.min_images = 2;
    capped.max_images = 4;
    JAGE_CHECK(r::plan_swapchain(capped, 0, 0, 5, true).images == 4 && r::plan_swapchain(capped, 0, 0, 1, true).images == 2);
    capped.max_images = 0;
    JAGE_CHECK(r::plan_swapchain(capped, 0, 0, 7, true).images == 7);
}

// A device within Vulkan's core limits offers the render targets and sample counts every Vulkan device has, and nothing beyond.
JAGE_TEST(null, the_vulkan_core_limits_keep_what_every_vulkan_device_has) {
    using r::TargetLimits;
    JAGE_CHECK(!r::within_target_limits(TargetLimits::VulkanCore, r::Format::RG11B10Float, r::TextureUsage::RenderTarget | r::TextureUsage::Sampled));
    JAGE_CHECK(r::within_target_limits(TargetLimits::VulkanCore, r::Format::RG11B10Float, r::TextureUsage::Sampled));
    JAGE_CHECK(r::within_target_limits(TargetLimits::VulkanCore, r::Format::RGBA16Float, r::TextureUsage::RenderTarget));
    JAGE_CHECK(r::within_target_limits(TargetLimits::None, r::Format::RG11B10Float, r::TextureUsage::RenderTarget));
    JAGE_CHECK(r::target_sample_counts(TargetLimits::VulkanCore, 0xFu) == 5u && r::target_sample_counts(TargetLimits::None, 0xFu) == 0xFu);
    // a host GPU of one sample (or one without 4) still lists the 4-sample pipelines every Vulkan device draws
    JAGE_CHECK(r::target_sample_counts(TargetLimits::VulkanCore, 1u) == 5u && r::target_sample_counts(TargetLimits::VulkanCore, 3u) == 5u);
    r::TargetLimits parsed = TargetLimits::None;
    JAGE_CHECK(r::parse_target_limits("vulkan-core", parsed) && parsed == TargetLimits::VulkanCore && r::target_limits_name(parsed) == "vulkan-core");
    JAGE_CHECK(!r::parse_target_limits("mali", parsed));
    std::unique_ptr<r::Device> native = r::create_device(r::DeviceDesc{});
    if (native && native->capabilities().backend != r::Backend::Null) {
        r::DeviceDesc limited;
        limited.target_limits = TargetLimits::VulkanCore;
        std::unique_ptr<r::Device> dev = r::create_device(limited);
        JAGE_CHECK(dev != nullptr && (dev->capabilities().sample_counts & ~5u) == 0 && (dev->capabilities().sample_counts & 4u) != 0);
        JAGE_CHECK(!dev->capabilities().device_scope_atomics);
        JAGE_CHECK(!dev->supports_format(r::Format::RG11B10Float, r::TextureUsage::RenderTarget));
        JAGE_CHECK(dev->supports_format(r::Format::RGBA16Float, r::TextureUsage::RenderTarget));
    }
}

// A retargeted list names the other target's keys and the device's frame format; pipelines of unknown shaders go.
JAGE_TEST(null, a_retargeted_list_takes_the_other_keys_and_the_frame_format) {
    auto dev = null_device();
    r::record_pipelines(true);
    const std::uint8_t code[4] = {1, 2, 3, 4};
    r::ShaderDesc vd;
    vd.code = code;
    vd.code_hash = 0x5111'0000'0000'0001ull;
    vd.name = "retarget-vs";
    r::ShaderDesc fd = vd;
    fd.stage = r::ShaderStage::Fragment;
    fd.code_hash = 0x5111'0000'0000'0002ull;
    fd.name = "retarget-fs";
    std::unique_ptr<r::ShaderObject> vs = dev->create_shader(vd), fs = dev->create_shader(fd);
    JAGE_CHECK(vs != nullptr && fs != nullptr);
    for (const r::Format f : {r::Format::BGRA8Unorm, r::Format::RGBA8Unorm, r::Format::RGBA16Float}) {
        r::GraphicsPipelineDesc pd;
        pd.vertex = vs.get();
        pd.fragment = fs.get();
        pd.color_formats[0] = f;
        pd.name = "retargeted";
        const r::PipelineHandle p = dev->create_graphics_pipeline(pd);
        JAGE_CHECK(p.valid());
        dev->destroy(p);
    }
    r::record_pipelines(false);
    std::map<std::uint64_t, r::RetargetedShader> other;
    other[vd.code_hash].key = 0x5222'0000'0000'0001ull;
    other[fd.code_hash].key = 0x5222'0000'0000'0002ull;
    const auto find = [&other](std::uint64_t k) { const auto it = other.find(k); return it != other.end() ? &it->second : nullptr; };
    const std::vector<std::uint8_t> list = r::recorded_pipelines();
    JAGE_CHECK(r::pipeline_list_size(r::retarget_pipeline_list(list, find)) == 3);
    const std::pair<r::Format, r::Format> formats[] = {{r::Format::BGRA8Unorm, r::Format::RGBA8Unorm}};
    const std::vector<std::uint8_t> mapped = r::retarget_pipeline_list(list, find, formats);
    JAGE_CHECK(r::pipeline_list_size(mapped) == 2);  // the BGRA8 pipeline is now the RGBA8 one
    std::map<std::uint64_t, r::RetargetedShader> same;
    for (const auto& [k, v] : other) same[v.key].key = v.key;
    const auto keep = [&same](std::uint64_t k) { const auto it = same.find(k); return it != same.end() ? &it->second : nullptr; };
    JAGE_CHECK(r::retarget_pipeline_list(mapped, keep, formats) == mapped);
    other.erase(fd.code_hash);
    JAGE_CHECK(r::pipeline_list_size(r::retarget_pipeline_list(list, find)) == 0);
}

// What each quality tier drew stands in the list: a tier's part has its pipelines, those no tier drew and the shaders they use.
JAGE_TEST(null, a_list_gives_the_pipelines_of_one_tier_and_keeps_the_tiers_through_a_merge_and_a_retarget) {
    auto dev = null_device();
    r::record_pipelines(true);
    const std::uint8_t code[4] = {1, 2, 3, 4};
    std::vector<std::unique_ptr<r::ShaderObject>> stages;
    std::map<std::uint64_t, r::RetargetedShader> other;
    for (std::uint64_t i = 0; i < 4; ++i) {
        r::ShaderDesc sd;
        sd.code = code;
        sd.stage = i == 0 ? r::ShaderStage::Vertex : r::ShaderStage::Fragment;
        sd.code_hash = 0x5111'0000'0000'0010ull + i;
        sd.name = "tier-stage";
        other[sd.code_hash].key = 0x5222'0000'0000'0010ull + i;
        stages.push_back(dev->create_shader(sd));
        JAGE_CHECK(stages.back() != nullptr);
    }
    // a pipeline of the vertex stage with fragment stage `i`, and the recording so far
    const auto drawn = [&](std::size_t i, r::Format format) {
        r::GraphicsPipelineDesc pd;
        pd.vertex = stages[0].get();
        pd.fragment = stages[i].get();
        pd.color_formats[0] = format;
        pd.name = "tier";
        const r::PipelineHandle h = dev->create_graphics_pipeline(pd);
        JAGE_CHECK(h.valid());
        dev->destroy(h);
        return r::recorded_pipelines();
    };
    const std::vector<std::uint8_t> shared = drawn(1, r::Format::RGBA8Unorm), low = drawn(2, r::Format::RGBA8Unorm), three = drawn(3, r::Format::BGRA8Unorm), all = drawn(1, r::Format::RGBA16Float);
    r::record_pipelines(false);
    const std::vector<std::uint8_t> high = r::merge_pipeline_lists(r::subtract_pipeline_lists(three, low), shared);
    const std::vector<std::uint8_t> list = r::merge_pipeline_lists(r::pipeline_list_with_tier(all, "low", low), r::pipeline_list_with_tier(all, "high", high));
    const auto stages_of = [](const std::vector<std::uint8_t>& l) {
        std::set<std::uint64_t> keys;
        for (const r::ListedPipeline& p : r::describe_pipeline_list(l)) keys.insert(p.second_key & 0xF);
        return keys;
    };
    const std::vector<std::uint8_t> at_low = r::pipeline_list_of_tier(list, "low"), at_high = r::pipeline_list_of_tier(list, "high");
    std::printf("    %zu pipelines, %zu at low, %zu at high, %zu bytes and %zu without the tiers\n", r::pipeline_list_size(list), r::pipeline_list_size(at_low), r::pipeline_list_size(at_high), list.size(), all.size());
    // the shared one, the tier's own and the one no tier drew
    JAGE_CHECK(r::pipeline_list_size(list) == 4 && r::pipeline_list_size(at_low) == 3 && r::pipeline_list_size(at_high) == 3);
    JAGE_CHECK(stages_of(at_low) == std::set<std::uint64_t>({1, 2}) && stages_of(at_high) == std::set<std::uint64_t>({1, 3}));
    // the other tier's shader goes with its pipeline
    JAGE_CHECK(list.size() - at_low.size() > all.size() - three.size() && at_low.size() < list.size());
    JAGE_CHECK(r::pipeline_list_of_tier(list, "ultra") == list && r::pipeline_list_of_tier(all, "low") == all);
    // a second record of a tier adds to what it drew
    JAGE_CHECK(r::pipeline_list_size(r::pipeline_list_of_tier(r::pipeline_list_with_tier(list, "low", three), "low")) == 4);
    const auto find = [&other](std::uint64_t k) { const auto it = other.find(k); return it != other.end() ? &it->second : nullptr; };
    const std::pair<r::Format, r::Format> formats[] = {{r::Format::BGRA8Unorm, r::Format::RGBA8Unorm}};
    const std::vector<std::uint8_t> there = r::retarget_pipeline_list(list, find, formats);
    JAGE_CHECK(r::pipeline_list_size(there) == 4 && stages_of(r::pipeline_list_of_tier(there, "low")) == std::set<std::uint64_t>({1, 2}) && stages_of(r::pipeline_list_of_tier(there, "high")) == std::set<std::uint64_t>({1, 3}));
}

JAGE_TEST(null, swapchain_vsync_count_is_kept_changed_and_capped) {
    auto dev = null_device();
    r::SwapchainDesc sd;
    sd.width = 64;
    sd.height = 64;
    sd.vsync_count = 2;
    const r::SwapchainHandle sc = dev->create_swapchain(sd);
    JAGE_CHECK(sc.valid() && dev->vsync_count(sc) == 2);
    dev->set_vsync_count(sc, 0);
    JAGE_CHECK(dev->vsync_count(sc) == 0);
    dev->set_vsync_count(sc, 9);
    JAGE_CHECK(dev->vsync_count(sc) == 4);
    dev->destroy_swapchain(sc);
}

JAGE_TEST(null, pipeline_keys_are_stable_and_state_sensitive) {
    auto dev = null_device();
    const std::uint8_t code[] = {1, 2, 3, 4};
    r::ShaderDesc vs; vs.stage = r::ShaderStage::Vertex; vs.code = code; vs.code_hash = 11;
    r::ShaderDesc fs; fs.stage = r::ShaderStage::Fragment; fs.code = code; fs.code_hash = 22;
    auto v = dev->create_shader(vs), f = dev->create_shader(fs);
    r::GraphicsPipelineDesc pd;
    pd.vertex = v.get(); pd.fragment = f.get();
    const std::uint64_t k1 = r::pipeline_key(pd);
    JAGE_CHECK(k1 == r::pipeline_key(pd));
    pd.blend[0].enabled = true;
    JAGE_CHECK(k1 != r::pipeline_key(pd));
    pd.blend[0].enabled = false;
    pd.depth.test = true;
    JAGE_CHECK(k1 != r::pipeline_key(pd));
    pd.depth.test = false;
    pd.color_formats[0] = r::Format::RGBA16Float;
    JAGE_CHECK(k1 != r::pipeline_key(pd));
    pd.color_formats[0] = r::Format::RGBA8Unorm;
    const r::PipelineHandle p1 = dev->create_graphics_pipeline(pd);
    const r::PipelineHandle p2 = dev->create_graphics_pipeline(pd);
    JAGE_CHECK(p1.valid() && p2.valid() && dev->frame_stats().pipeline_misses == 1);  // the second is a cache hit
}

// DeviceDesc::proven_pipelines holds whole descriptions: another shader under the same state is made, another backend's file and one that is none leave every pipeline to the driver.
JAGE_TEST(null, a_proven_pipeline_costs_the_driver_nothing_and_another_shader_in_it_does) {
    const jage::test::TempDir tmp("rhi-proven");
    const std::string file = jage::platform::join(tmp.path(), "pipelines.made");
    const auto misses = [&](const std::string& proven, std::uint64_t fragment_key) {
        r::DeviceDesc dd;
        dd.backend = r::Backend::Null;
        dd.prefer_native = false;
        dd.proven_pipelines = proven;
        std::unique_ptr<r::Device> dev = r::create_device(dd);
        JAGE_CHECK(dev != nullptr);
        if (dev == nullptr) return std::uint32_t{99};
        const std::uint8_t code[] = {1, 2, 3, 4};
        r::ShaderDesc vs; vs.stage = r::ShaderStage::Vertex; vs.code = code; vs.code_hash = 41;
        r::ShaderDesc fs; fs.stage = r::ShaderStage::Fragment; fs.code = code; fs.code_hash = fragment_key;
        r::record_pipelines(true);
        const auto v = dev->create_shader(vs), f = dev->create_shader(fs);
        r::GraphicsPipelineDesc pd;
        pd.vertex = v.get(); pd.fragment = f.get();
        JAGE_CHECK(dev->create_graphics_pipeline(pd).valid());
        r::record_pipelines(false);
        return static_cast<std::uint32_t>(dev->frame_stats().pipeline_misses);
    };
    JAGE_CHECK(misses({}, 42) == 1);
    const std::set<std::uint64_t> made = r::made_graphics_pipelines();
    JAGE_CHECK(made.size() == 1 && jage::shaders::write_made_pipelines(file, {"null", made}));
    JAGE_CHECK(misses(file, 42) == 0 && r::made_graphics_pipelines() == made);
    JAGE_CHECK(misses(file, 43) == 1 && r::made_graphics_pipelines() != made);
    JAGE_CHECK(jage::shaders::write_made_pipelines(file, {"metal", made}) && misses(file, 42) == 1);
    JAGE_CHECK(jage::platform::write_text(file, "no list\n") && misses(file, 42) == 1);
}

// A lazy pipeline makes nothing when described, one pipeline at its first get from any thread, and nothing again; release destroys it.
// What a thread makes under UncountedCompiles counts in neither compiled_objects nor compile_stats.
JAGE_TEST(null, a_lazy_pipeline_is_made_at_its_first_use_and_uncounted_compiles_stay_out_of_the_counts) {
    auto dev = null_device();
    const std::uint8_t code[] = {1, 2, 3, 4};
    r::ShaderDesc vs; vs.stage = r::ShaderStage::Vertex; vs.code = code; vs.code_hash = 31;
    r::ShaderDesc fs; fs.stage = r::ShaderStage::Fragment; fs.code = code; fs.code_hash = 32;
    auto v = dev->create_shader(vs), f = dev->create_shader(fs);
    r::GraphicsPipelineDesc pd;
    pd.vertex = v.get(); pd.fragment = f.get();
    std::string name = "lazy-test";
    pd.name = name;
    r::LazyPipeline lazy;
    const std::uint64_t before = r::compiled_objects();
    lazy.describe(*dev, pd);
    name = "changed";  // the description keeps its own name
    JAGE_CHECK(lazy.described() && !lazy.made() && r::compiled_objects() == before);
    const auto unmade = [&dev] { return r::pipeline_list_size(r::described_pipelines_without({}, dev.get())); };
    const std::size_t described = unmade();
    r::PipelineHandle got[4];
    std::vector<std::thread> threads;
    for (r::PipelineHandle& g : got) threads.emplace_back([&lazy, &g] { g = lazy.get(); });
    for (std::thread& t : threads) t.join();
    JAGE_CHECK(lazy.made() && got[0].valid() && dev->alive(got[0]) && r::compiled_objects() == before + 1);
    for (const r::PipelineHandle& g : got) JAGE_CHECK(g.index == got[0].index && g.generation == got[0].generation);
    JAGE_CHECK(lazy.get().index == got[0].index && r::compiled_objects() == before + 1);
    // a list of what is still to be made leaves it out while it stands, with no recording on
    JAGE_CHECK(unmade() + 1 == described && r::pipeline_list_size(r::described_pipelines_without({})) >= described);
    lazy.release();
    JAGE_CHECK(!lazy.made() && !dev->alive(got[0]) && unmade() == described);
    r::ComputePipelineDesc cd;
    r::ShaderDesc cs; cs.stage = r::ShaderStage::Compute; cs.code = code; cs.code_hash = 33;
    auto c = dev->create_shader(cs);
    cd.compute = c.get();
    cd.name = "lazy-compute";
    r::LazyPipeline compute;
    compute.describe(*dev, cd);
    const std::uint64_t counted = r::compiled_objects();
    const r::CompileStats stats = r::compile_stats();
    r::PipelineHandle quiet;
    std::thread beside([&compute, &quiet] { const r::UncountedCompiles uncounted; JAGE_CHECK(r::compiles_uncounted()); quiet = compute.get(); });
    beside.join();
    JAGE_CHECK(quiet.valid() && !r::compiles_uncounted() && r::compiled_objects() == counted && r::compile_stats().pipelines == stats.pipelines);
    compute.release();
}

namespace {
struct HeldToTheEnd {
    std::unique_ptr<r::Device> device;
    std::unique_ptr<r::LazyPipeline> lazy;
    ~HeldToTheEnd() { if (lazy != nullptr) lazy->release(); }
};
HeldToTheEnd g_held_to_the_end;  // made before main, so it ends after the statics of functions
}  // namespace

// A pipeline a static still holds is given back while the program ends; a fault there ends this run with an abort after its last test.
JAGE_TEST(null, a_lazy_pipeline_a_static_holds_ends_with_the_program) {
    HeldToTheEnd& held = g_held_to_the_end;
    held.device = null_device();
    const std::uint8_t code[] = {1, 2, 3, 4};
    r::ShaderDesc vs; vs.stage = r::ShaderStage::Vertex; vs.code = code; vs.code_hash = 51;
    r::ShaderDesc fs; fs.stage = r::ShaderStage::Fragment; fs.code = code; fs.code_hash = 52;
    const auto v = held.device->create_shader(vs), f = held.device->create_shader(fs);
    r::GraphicsPipelineDesc pd;
    pd.vertex = v.get(); pd.fragment = f.get();
    pd.name = "held-to-the-end";
    held.lazy = std::make_unique<r::LazyPipeline>();
    held.lazy->describe(*held.device, pd);
    JAGE_CHECK(held.lazy->get().valid() && held.lazy->made());
}

JAGE_TEST(null, the_last_owner_releases_off_frame_builds) {
    auto dev = null_device();
    r::set_lazy_pipelines_off_frame(*dev, true);
    r::set_lazy_pipelines_off_frame(*dev, true);
    r::set_lazy_pipelines_off_frame(*dev, false);
    const auto caller = std::this_thread::get_id();
    std::thread::id made;
    r::OffFrameBuild build;
    const bool immediate = build.ready(*dev, [&] { made = std::this_thread::get_id(); });
    build.wait();
    std::printf("    one owner left, first build on %s\n", made == caller ? "caller" : "worker");
    JAGE_CHECK(!immediate && build.done() && made != std::thread::id{} && made != caller);
    r::set_lazy_pipelines_off_frame(*dev, false);
    build.reset();
    JAGE_CHECK(build.ready(*dev, [&] { made = std::this_thread::get_id(); }));
    build.wait();
    JAGE_CHECK(made == caller);
}

// OffFrameBuild runs on the lazy pipelines' threads when off-frame is on; wait synchronises completion, finish makes it now, reset cancels/rewinds it.
JAGE_TEST(null, off_frame_build_runs_on_the_worker_and_wait_finish_and_reset_synchronise) {
    auto dev = null_device();
    const std::uint64_t self = jage::platform::current_thread_id();
    r::set_lazy_pipelines_off_frame(*dev, true);
    r::OffFrameBuild b;
    std::atomic<std::uint64_t> ran_on{0};
    std::atomic<int> runs{0};
    JAGE_CHECK(!b.started() && !b.done());
    const bool immediate = b.ready(*dev, [&] {
        jage::platform::sleep_ns(10'000'000);
        ran_on.store(jage::platform::current_thread_id(), std::memory_order_release);
        runs.fetch_add(1, std::memory_order_relaxed);
    });
    JAGE_CHECK(!immediate && b.started());
    b.wait();
    JAGE_CHECK(b.done() && runs.load() == 1 && ran_on.load() != 0 && ran_on.load() != self);
    b.reset();
    JAGE_CHECK(!b.started() && !b.done());
    // reset on a build queued behind running ones cancels it without running its work
    std::atomic<bool> gate{false};
    std::atomic<int> entered{0}, queued_runs{0};
    std::vector<r::OffFrameBuild> blockers(r::lazy_threads());
    r::OffFrameBuild queued;
    for (r::OffFrameBuild& blocker : blockers)
        JAGE_CHECK(!blocker.ready(*dev, [&] {
            entered.fetch_add(1, std::memory_order_release);
            while (!gate.load(std::memory_order_acquire)) jage::platform::sleep_ns(1'000'000);
        }));
    JAGE_CHECK(!queued.ready(*dev, [&] { queued_runs.fetch_add(1, std::memory_order_relaxed); }));
    // several run side by side where the process may use enough threads
    const int beside = static_cast<int>(std::clamp(jage::platform::usable_threads() / 4, 1u, 4u));
    JAGE_CHECK(blockers.size() == static_cast<std::size_t>(beside));
    for (const jage::test::HangDeadline deadline; entered.load(std::memory_order_acquire) < beside && deadline.open();) jage::platform::sleep_ns(1'000'000);
    JAGE_CHECK(entered.load() == beside && r::lazy_work().unfinished > blockers.size());
    queued.reset();
    JAGE_CHECK(!queued.started() && !queued.done() && queued_runs.load() == 0);
    // finish takes a build no thread has begun onto the calling thread, and waits for one that runs
    std::atomic<std::uint64_t> finished_on{0};
    JAGE_CHECK(!queued.ready(*dev, [&] { finished_on.store(jage::platform::current_thread_id(), std::memory_order_release); }) && queued.pending());
    queued.finish();
    JAGE_CHECK(queued.done() && !queued.pending() && finished_on.load() == self && !blockers[0].done());
    std::thread opens([&] { jage::platform::sleep_ns(5'000'000); gate.store(true, std::memory_order_release); });
    blockers[0].finish();
    JAGE_CHECK(blockers[0].done() && gate.load());
    opens.join();
    for (r::OffFrameBuild& blocker : blockers) blocker.wait();
    r::set_lazy_pipelines_off_frame(*dev, false);
    const bool sync_now = b.ready(*dev, [&] {
        ran_on.store(jage::platform::current_thread_id(), std::memory_order_release);
        runs.fetch_add(1, std::memory_order_relaxed);
    });
    JAGE_CHECK(sync_now && b.done() && runs.load() == 2 && ran_on.load() == self);
}

// Two descriptions that differ only in alpha to coverage are two pipelines, a pipeline list keeps the flag, and a second device replaying
// the list hands the covered pipeline to its first create without a miss.
JAGE_TEST(null, alpha_to_coverage_is_part_of_the_pipeline_key_and_list) {
    const jage::test::TempDir cache_tmp("rhi-coverage", false);
    const std::string saved = jage::shaders::cache_directory();
    jage::shaders::set_cache_directory(cache_tmp.path());
    const jage::shaders::Target target = jage::shaders::Target::Spirv;
    auto dev = null_device(), other = null_device();
    std::vector<r::ShaderBinding> vb, fb, ovb, ofb;
    r::record_pipelines(true);
    std::unique_ptr<r::ShaderObject> vs = r::testing::flat_shader(*dev, target, "vsMain", r::ShaderStage::Vertex, vb), fs = r::testing::flat_shader(*dev, target, "fsMain", r::ShaderStage::Fragment, fb);
    JAGE_CHECK(vs != nullptr && fs != nullptr);
    if (vs == nullptr || fs == nullptr) { r::record_pipelines(false); jage::shaders::set_cache_directory(saved); return; }
    const r::VertexAttribute attribute{0, r::VertexFormat::Float3, 0, 0, "POSITION", 0};
    const r::VertexBufferLayout layout{12, false, false};
    const auto describe = [&](const r::ShaderObject* v, const r::ShaderObject* f, bool covered) {
        r::GraphicsPipelineDesc pd;
        pd.vertex = v; pd.fragment = f;
        pd.attributes = std::span<const r::VertexAttribute>(&attribute, 1);
        pd.vertex_buffers = std::span<const r::VertexBufferLayout>(&layout, 1);
        pd.samples = 4;
        pd.alpha_to_coverage = covered;
        return pd;
    };
    JAGE_CHECK(r::pipeline_key(describe(vs.get(), fs.get(), false)) != r::pipeline_key(describe(vs.get(), fs.get(), true)));
    // a depth-only description sets nothing on the backend, though its key keeps the flag
    r::GraphicsPipelineDesc depth_only = describe(vs.get(), nullptr, true);
    depth_only.color_count = 0;
    JAGE_CHECK(r::alpha_coverage_applies(describe(vs.get(), fs.get(), true)) && !r::alpha_coverage_applies(depth_only) && !r::alpha_coverage_applies(describe(vs.get(), fs.get(), false)));
    const r::PipelineHandle plain = dev->create_graphics_pipeline(describe(vs.get(), fs.get(), false));
    const r::PipelineHandle soft = dev->create_graphics_pipeline(describe(vs.get(), fs.get(), true));
    r::record_pipelines(false);
    JAGE_CHECK(plain.valid() && soft.valid() && dev->frame_stats().pipeline_misses == 2);
    const std::vector<std::uint8_t> list = r::recorded_pipelines();
    const std::vector<r::ListedPipeline> listed = r::describe_pipeline_list(list);
    std::size_t with = 0, without = 0;
    for (const r::ListedPipeline& lp : listed) {
        const bool named = r::listed_pipeline_line(lp).find(", alpha to coverage") != std::string::npos;
        if (lp.alpha_to_coverage && named) ++with;
        if (!lp.alpha_to_coverage && !named) ++without;
    }
    std::printf("    %zu listed: %zu with alpha to coverage, %zu without\n", listed.size(), with, without);
    JAGE_CHECK(listed.size() == 2 && with == 1 && without == 1);
    const std::size_t replayed = r::replay_pipelines(*other, list);
    std::unique_ptr<r::ShaderObject> ovs = r::testing::flat_shader(*other, target, "vsMain", r::ShaderStage::Vertex, ovb), ofs = r::testing::flat_shader(*other, target, "fsMain", r::ShaderStage::Fragment, ofb);
    JAGE_CHECK(ovs != nullptr && ofs != nullptr);
    if (ovs != nullptr && ofs != nullptr) {
        const std::uint64_t misses = other->frame_stats().pipeline_misses;
        const std::size_t kept_before = other->kept_ahead();
        const r::PipelineHandle kept = other->create_graphics_pipeline(describe(ovs.get(), ofs.get(), true));
        std::printf("    replayed %zu on a second device; the covered create: %llu misses, kept ahead %zu then %zu\n", replayed,
                    static_cast<unsigned long long>(other->frame_stats().pipeline_misses - misses), kept_before, other->kept_ahead());
        JAGE_CHECK(replayed == 2 && kept.valid() && other->frame_stats().pipeline_misses == misses && other->kept_ahead() + 1 == kept_before);
    }
    jage::shaders::set_cache_directory(saved);
}

// Bug: a replay took the pipelines kept ahead and held what it made until its whole list was through, so a create beside it built its own.
JAGE_TEST(null, a_create_beside_a_running_replay_takes_the_kept_pipeline_and_builds_nothing) {
    const jage::test::TempDir cache_tmp("rhi-ahead-beside", false);
    const std::string saved = jage::shaders::cache_directory();
    jage::shaders::set_cache_directory(cache_tmp.path());
    const jage::shaders::Target target = jage::shaders::Target::Spirv;
    auto dev = null_device(), kept_device = null_device(), fresh_device = null_device();
    std::vector<r::ShaderBinding> vb, fb, kvb, kfb, nvb, nfb;
    r::record_pipelines(true);
    std::unique_ptr<r::ShaderObject> vs = r::testing::flat_shader(*dev, target, "vsMain", r::ShaderStage::Vertex, vb), fs = r::testing::flat_shader(*dev, target, "fsMain", r::ShaderStage::Fragment, fb);
    JAGE_CHECK(vs != nullptr && fs != nullptr);
    if (vs == nullptr || fs == nullptr) { r::record_pipelines(false); jage::shaders::set_cache_directory(saved); return; }
    const r::VertexAttribute attribute{0, r::VertexFormat::Float3, 0, 0, "POSITION", 0};
    const r::VertexBufferLayout layout{12, false, false};
    constexpr std::size_t kListed = 4;
    const auto describe = [&](const r::ShaderObject* v, const r::ShaderObject* f, std::size_t variant) {
        r::GraphicsPipelineDesc pd;
        pd.vertex = v; pd.fragment = f;
        pd.attributes = std::span<const r::VertexAttribute>(&attribute, 1);
        pd.vertex_buffers = std::span<const r::VertexBufferLayout>(&layout, 1);
        pd.raster.cull = (variant & 1) != 0 ? r::CullMode::Back : r::CullMode::None;
        pd.raster.front = (variant & 2) != 0 ? r::FrontFace::Clockwise : r::FrontFace::CounterClockwise;
        return pd;
    };
    for (std::size_t i = 0; i < kListed; ++i) JAGE_CHECK(dev->create_graphics_pipeline(describe(vs.get(), fs.get(), i)).valid());
    r::record_pipelines(false);
    const std::vector<std::uint8_t> list = r::recorded_pipelines();
    JAGE_CHECK(r::pipeline_list_size(list) == kListed);
    // the replay as a job beside play runs it: uncounted, and held open when half of its pipelines are dealt with
    struct Held {
        std::atomic<bool> reached{false}, release{false}, done{false};
        std::size_t made = 0;
    };
    const auto replay_held = [&list](r::Device& device, Held& held) {
        return std::thread([&list, &device, &held] {
            const r::UncountedCompiles beside_play;
            int runs = 0;
            const r::ParallelFor half = [&runs, &held](std::size_t count, const std::function<void(std::size_t)>& body) {
                const bool pipelines = ++runs == 2;
                for (std::size_t i = 0; i < count; ++i) {
                    if (pipelines && i == count / 2) {
                        held.reached.store(true, std::memory_order_release);
                        while (!held.release.load(std::memory_order_acquire)) p::sleep_ns(1'000'000);
                    }
                    body(i);
                }
            };
            held.made = r::replay_pipelines(device, list, nullptr, half);
            held.done.store(true, std::memory_order_release);
        });
    };
    struct Asked { std::size_t kept_at_hold = 0, kept_after = 0, made = 0; std::uint64_t built = 0; bool held = false; };
    // a frame asks for every listed pipeline while the replay is held: what it builds itself is counted as play's
    const auto ask_beside = [&](r::Device& device, const r::ShaderObject* v, const r::ShaderObject* f) {
        Asked a;
        Held held;
        std::thread job = replay_held(device, held);
        while (!held.reached.load(std::memory_order_acquire) && !held.done.load(std::memory_order_acquire)) p::sleep_ns(1'000'000);
        a.held = held.reached.load(std::memory_order_acquire);
        a.kept_at_hold = device.kept_ahead();
        const std::uint64_t before = r::compile_stats().pipelines;
        for (std::size_t i = 0; i < kListed; ++i) JAGE_CHECK(device.create_graphics_pipeline(describe(v, f, i)).valid());
        a.built = r::compile_stats().pipelines - before;
        a.kept_after = device.kept_ahead();
        held.release.store(true, std::memory_order_release);
        job.join();
        a.made = held.made;
        return a;
    };
    std::unique_ptr<r::ShaderObject> kvs = r::testing::flat_shader(*kept_device, target, "vsMain", r::ShaderStage::Vertex, kvb), kfs = r::testing::flat_shader(*kept_device, target, "fsMain", r::ShaderStage::Fragment, kfb);
    std::unique_ptr<r::ShaderObject> nvs = r::testing::flat_shader(*fresh_device, target, "vsMain", r::ShaderStage::Vertex, nvb), nfs = r::testing::flat_shader(*fresh_device, target, "fsMain", r::ShaderStage::Fragment, nfb);
    JAGE_CHECK(kvs != nullptr && kfs != nullptr && nvs != nullptr && nfs != nullptr);
    if (kvs != nullptr && kfs != nullptr && nvs != nullptr && nfs != nullptr) {
        // every listed pipeline is kept ahead before the job starts: all four stay where a create finds them
        std::size_t first = 0;
        {
            const r::UncountedCompiles beside_play;
            first = r::replay_pipelines(*kept_device, list);
        }
        const std::size_t kept_first = kept_device->kept_ahead();
        const Asked kept = ask_beside(*kept_device, kvs.get(), kfs.get());
        std::printf("    kept ahead before the job: %zu replayed and %zu kept; at the hold %zu kept, the frame built %llu of %zu, %zu kept after it, the job dealt with %zu\n", first, kept_first,
                    kept.kept_at_hold, static_cast<unsigned long long>(kept.built), kListed, kept.kept_after, kept.made);
        JAGE_CHECK(first == kListed && kept_first == kListed && kept.held && kept.made == kListed);
        JAGE_CHECK(kept.kept_at_hold == kListed && kept.built == 0 && kept.kept_after == 0);
        // nothing is kept before the job starts: the half it made is kept at once, and the frame builds only the half not yet made
        const Asked fresh = ask_beside(*fresh_device, nvs.get(), nfs.get());
        std::printf("    nothing kept before the job: at the hold %zu kept, the frame built %llu of %zu, %zu kept after it, the job dealt with %zu\n", fresh.kept_at_hold,
                    static_cast<unsigned long long>(fresh.built), kListed, fresh.kept_after, fresh.made);
        JAGE_CHECK(fresh.held && fresh.made == kListed);
        JAGE_CHECK(fresh.kept_at_hold == kListed / 2 && fresh.built == kListed / 2 && fresh.kept_after == 0);

        // At boot the first publication lets the loader request the whole list before replay reaches the rest.
        auto loading = null_device();
        std::vector<r::ShaderBinding> lvb, lfb;
        const auto lv = r::testing::flat_shader(*loading, target, "vsMain", r::ShaderStage::Vertex, lvb);
        const auto lf = r::testing::flat_shader(*loading, target, "fsMain", r::ShaderStage::Fragment, lfb);
        r::record_pipelines(true);
        const std::uint64_t before = r::compile_stats().pipelines;
        r::BootReplay boot;
        boot.first_made = [&] {
            for (std::size_t i = 0; i < kListed; ++i) JAGE_CHECK(loading->create_graphics_pipeline(describe(lv.get(), lf.get(), i)).valid());
        };
        const std::size_t replayed = boot.replay(*loading, list);
        const std::size_t skipped = boot.finish();
        r::record_pipelines(false);
        std::printf("    beside boot: %zu replayed, %zu made by boot, %zu kept\n", replayed, skipped, loading->kept_ahead());
        JAGE_CHECK(replayed == 1 && skipped == kListed - 1 && loading->kept_ahead() == 0);
        JAGE_CHECK(r::compile_stats().pipelines - before == kListed);
    }
    jage::shaders::set_cache_directory(saved);
}

JAGE_TEST(null, capture_outputs_are_part_of_the_pipeline_key_and_list) {
    const jage::test::TempDir cache_tmp("rhi-capture-list", false);
    const std::string saved = jage::shaders::cache_directory();
    jage::shaders::set_cache_directory(cache_tmp.path());
    const jage::shaders::Target target = jage::shaders::Target::Spirv;
    const auto gl_null = [] {
        r::DeviceDesc d;
        d.backend = r::Backend::Null;
        d.prefer_native = false;
        d.device_class = r::DeviceClass::Gl31;
        d.validation = true;
        d.frames_in_flight = 2;
        return r::create_device(d);
    };
    auto dev = gl_null(), other = gl_null();
    JAGE_CHECK(dev != nullptr && other != nullptr && dev->capabilities().vertex_capture);
    std::vector<r::ShaderBinding> vb, ovb;
    r::record_pipelines(true);
    std::unique_ptr<r::ShaderObject> vs = r::testing::flat_shader(*dev, target, "vsMain", r::ShaderStage::Vertex, vb);
    JAGE_CHECK(vs != nullptr);
    if (vs == nullptr) { r::record_pipelines(false); jage::shaders::set_cache_directory(saved); return; }
    const std::string_view kFour[] = {"jage_var_0", "jage_var_1", "jage_var_2", "jage_var_3"};
    const std::string_view kOne[] = {"jage_var_0"};
    const auto describe = [&](const r::ShaderObject* v, std::span<const std::string_view> outputs) {
        r::GraphicsPipelineDesc pd;
        pd.vertex = v;
        pd.color_count = 0;
        pd.capture_outputs = outputs;
        pd.name = "vfx-particles-capture";
        return pd;
    };
    JAGE_CHECK(r::pipeline_key(describe(vs.get(), kFour)) != r::pipeline_key(describe(vs.get(), kOne)));
    JAGE_CHECK(r::pipeline_key(describe(vs.get(), kOne)) != r::pipeline_key(describe(vs.get(), {})));
    const r::PipelineHandle four = dev->create_graphics_pipeline(describe(vs.get(), kFour));
    const r::PipelineHandle one = dev->create_graphics_pipeline(describe(vs.get(), kOne));
    r::record_pipelines(false);
    JAGE_CHECK(four.valid() && one.valid() && dev->frame_stats().pipeline_misses == 2);
    const std::vector<std::uint8_t> list = r::recorded_pipelines();
    const std::vector<r::ListedPipeline> listed = r::describe_pipeline_list(list);
    std::size_t saw_four = 0, saw_one = 0;
    for (const r::ListedPipeline& lp : listed) {
        const std::string line = r::listed_pipeline_line(lp);
        if (lp.capture_outputs.size() == 4 && line.find(", capture jage_var_0 jage_var_1 jage_var_2 jage_var_3") != std::string::npos) ++saw_four;
        if (lp.capture_outputs.size() == 1 && lp.capture_outputs[0] == "jage_var_0" && line.find(", capture jage_var_0") != std::string::npos) ++saw_one;
    }
    std::printf("    capture list: %zu listed pipelines (%zu with 4 outputs, %zu with 1)\n", listed.size(), saw_four, saw_one);
    JAGE_CHECK(listed.size() == 2 && saw_four == 1 && saw_one == 1);
    const std::size_t replayed = r::replay_pipelines(*other, list);
    std::unique_ptr<r::ShaderObject> ovs = r::testing::flat_shader(*other, target, "vsMain", r::ShaderStage::Vertex, ovb);
    JAGE_CHECK(ovs != nullptr);
    if (ovs != nullptr) {
        const std::uint64_t misses = other->frame_stats().pipeline_misses;
        const std::size_t kept_before = other->kept_ahead();
        const r::PipelineHandle h4 = other->create_graphics_pipeline(describe(ovs.get(), kFour));
        const r::PipelineHandle h1 = other->create_graphics_pipeline(describe(ovs.get(), kOne));
        std::printf("    replayed %zu: misses %llu, kept_ahead %zu -> %zu\n", replayed,
                    static_cast<unsigned long long>(other->frame_stats().pipeline_misses - misses), kept_before, other->kept_ahead());
        JAGE_CHECK(replayed == 2 && h4.valid() && h1.valid() && other->frame_stats().pipeline_misses == misses && other->kept_ahead() + 2 == kept_before);
        // Null GL device with vertex_capture accepts capture_vertices as a validated no-op.
        r::BufferDesc bd;
        bd.size = 64;
        bd.usage = r::BufferUsage::Vertex;
        const r::BufferHandle out_buf = other->create_buffer(bd);
        r::CommandList* cl = other->create_command_list(r::QueueType::Graphics, "null-capture");
        const std::uint64_t errs_before_cap = jage::core::diagnostic_counts().error;
        cl->begin();
        JAGE_CHECK(cl->capture_vertices(h4, {}, out_buf, 0, 0, 4));
        cl->end();
        other->destroy_command_list(cl);
        other->destroy(out_buf);
        JAGE_CHECK(jage::core::diagnostic_counts().error == errs_before_cap);
    }
    // Replaying capture records on a device without vertex_capture drops them cleanly with zero rhi errors.
    auto plain = null_device();
    const std::uint64_t errs_before = jage::core::diagnostic_counts().error;
    const std::vector<std::uint8_t> supported = r::supported_pipeline_list(list, plain->capabilities());
    const std::size_t plain_replayed = r::replay_pipelines(*plain, list);
    JAGE_CHECK(r::pipeline_list_size(supported) == 0 && plain_replayed == 0 && jage::core::diagnostic_counts().error == errs_before);
    jage::shaders::set_cache_directory(saved);
}

namespace {
std::string g_list_notes;
void collect_list_notes(const jage::core::Diagnostic& d, void*) { if (d.subsystem == "rhi") g_list_notes += std::string(d.message) + "\n"; }
}  // namespace

// A list of the format before (a user's loading cache, a game packed by an older engine) reads as empty with one note and replays nothing.
JAGE_TEST(null, a_pipeline_list_of_an_older_format_is_ignored_with_a_note) {
    auto dev = null_device();
    std::vector<std::uint8_t> stale = {'S', 'F', 'P', 'I', 'P', 'E', '0', '3', 4, 0, 0, 0, 'G', 1, 2, 3};
    void* user = nullptr;
    const jage::core::DiagnosticSink before = jage::core::diagnostic_sink(&user);
    g_list_notes.clear();
    jage::core::set_diagnostic_sink(&collect_list_notes, nullptr);
    const std::vector<std::uint8_t> merged = r::merge_pipeline_lists(stale, {});
    const std::size_t listed = r::pipeline_list_size(stale), replayed = r::replay_pipelines(*dev, stale);
    const std::string stale_notes = g_list_notes;
    g_list_notes.clear();
    const std::size_t merged_size = r::pipeline_list_size(merged);
    const std::string merged_notes = g_list_notes;
    jage::core::set_diagnostic_sink(before, user);
    const auto count_of = [](const std::string& text, std::string_view line) { std::size_t n = 0; for (std::size_t at = text.find(line); at != std::string::npos; at = text.find(line, at + 1)) ++n; return n; };
    constexpr std::string_view kNote = "a pipeline list in the format SFPIPE03 is ignored: this engine reads SFPIPE04\n";
    std::printf("    listed %zu, replayed %zu, merged %zu pipelines; %zu notes on the three reads of the old list, %zu on the merged one\n", listed, replayed, merged_size,
                count_of(stale_notes, kNote), count_of(merged_notes, kNote));
    JAGE_CHECK(!r::is_pipeline_list(stale) && r::is_pipeline_list(merged) && listed == 0 && replayed == 0 && merged_size == 0);
    JAGE_CHECK(count_of(stale_notes, kNote) == 3 && stale_notes.size() == 3 * kNote.size() && merged_notes.empty());
    JAGE_CHECK(r::pipeline_list_format_of(stale) == "SFPIPE03" && r::pipeline_list_format_of(merged) == r::pipeline_list_format() && r::pipeline_list_format() == "SFPIPE04" &&
               r::pipeline_list_format_of(std::vector<std::uint8_t>{'n', 'o', 't', ' ', 'a', ' ', 'l', 'i', 's', 't'}).empty());
}

// Bugs: of two listed pipelines whose stages compile alike the second was destroyed (player.prewarm_run), and a create of other stages
// that compile alike took a listed pipeline (renderer.probegpu): the stock matches the listed stages, not the compiled code.
JAGE_TEST(null, a_pipeline_kept_ahead_is_taken_only_by_a_create_of_its_listed_stages) {
    auto dev = null_device();
    const std::uint8_t code[4] = {1, 2, 3, 4};
    r::ShaderDesc vd;
    vd.code = code;
    vd.code_hash = 0x5ee0'000c'0000'0001ull;
    r::ShaderDesc twin = vd, unlisted = vd;
    twin.code_hash = 0x5ee0'000c'0000'0002ull;
    unlisted.code_hash = 0x5ee0'000c'0000'0003ull;
    std::unique_ptr<r::ShaderObject> a = dev->create_shader(vd), b = dev->create_shader(twin), c = dev->create_shader(unlisted);
    JAGE_CHECK(a != nullptr && b != nullptr && c != nullptr);
    if (a == nullptr || b == nullptr || c == nullptr) return;
    r::GraphicsPipelineDesc pa, pb, pc;
    pa.vertex = a.get();
    pb.vertex = b.get();
    pc.vertex = c.get();
    JAGE_CHECK(r::pipeline_key(pa) == r::pipeline_key(pb) && r::pipeline_key(pa) == r::pipeline_key(pc));
    const r::PipelineHandle first = dev->create_graphics_pipeline(pa), second = dev->create_graphics_pipeline(pb);
    JAGE_CHECK(first.valid() && second.valid() && first != second);
    dev->keep_ahead(first);
    dev->keep_ahead(second);
    const std::size_t kept = dev->kept_ahead();
    const r::PipelineHandle other_stages = dev->create_graphics_pipeline(pc);
    const std::size_t after_other = dev->kept_ahead();
    const r::PipelineHandle two = dev->create_graphics_pipeline(pb), one = dev->create_graphics_pipeline(pa);
    std::printf("    %zu kept ahead, %zu after a create of other stages that compile alike, %zu after both listed creates\n", kept, after_other, dev->kept_ahead());
    JAGE_CHECK(kept == 2 && after_other == 2 && dev->kept_ahead() == 0 && one == first && two == second && other_stages != first && other_stages != second);
    for (const r::PipelineHandle h : {one, two, other_stages}) dev->destroy(h);
}

// A listed pipeline the replay cannot make is named with its stages' entries and the reason, not passed over in silence.
JAGE_TEST(null, a_listed_pipeline_the_replay_cannot_make_is_named_with_its_reason) {
    const jage::test::TempDir cache_tmp("rhi-unmade", false);
    const std::string saved = jage::shaders::cache_directory();
    jage::shaders::set_cache_directory(cache_tmp.path());  // empty: neither stage reads
    auto dev = null_device();
    const std::uint8_t code[4] = {1, 2, 3, 4};
    r::ShaderDesc vd;
    vd.code = code;
    vd.code_hash = 0x5ee0'000a'0000'0001ull;
    vd.entry = "vsUnread";
    r::ShaderDesc fd = vd;
    fd.stage = r::ShaderStage::Fragment;
    fd.code_hash = 0x5ee0'000b'0000'0001ull;
    fd.entry = "fsUnread";
    r::record_pipelines(true);
    std::unique_ptr<r::ShaderObject> vs = dev->create_shader(vd), fs = dev->create_shader(fd);
    r::GraphicsPipelineDesc pd;
    pd.vertex = vs.get();
    pd.fragment = fs.get();
    pd.color_formats[0] = r::Format::RGBA8Unorm;
    const r::PipelineHandle h = vs != nullptr && fs != nullptr ? dev->create_graphics_pipeline(pd) : r::PipelineHandle{};
    r::record_pipelines(false);
    if (h.valid()) dev->destroy(h);
    const std::vector<std::uint8_t> list = r::recorded_pipelines();
    void* user = nullptr;
    const jage::core::DiagnosticSink before = jage::core::diagnostic_sink(&user);
    g_list_notes.clear();
    jage::core::set_diagnostic_sink(&collect_list_notes, nullptr);
    const std::size_t replayed = r::replay_pipelines(*dev, list);
    const std::string notes = g_list_notes;
    jage::core::set_diagnostic_sink(before, user);
    jage::shaders::set_cache_directory(saved);
    std::printf("    %zu listed, %zu replayed: %s", r::pipeline_list_size(list), replayed, notes.c_str());
    JAGE_CHECK(h.valid() && r::pipeline_list_size(list) == 1 && replayed == 0);
    JAGE_CHECK(notes == "pipeline list: graphics vsUnread 5ee0000a + fsUnread 5ee0000b was not made ahead: its stage vsUnread 5ee0000a is in neither the shader pack nor the cache\n");
}

// A listed pipeline of a sample count the replaying device lacks is left out with one note and not tried, its own shaders with it.
JAGE_TEST(null, a_listed_pipeline_of_a_sample_count_the_device_lacks_is_left_out) {
    const jage::test::TempDir cache_tmp("rhi-samples", false);
    const std::string saved = jage::shaders::cache_directory();
    jage::shaders::set_cache_directory(cache_tmp.path());
    const jage::shaders::Target target = jage::shaders::Target::Spirv;
    r::DeviceDesc limited_desc;
    limited_desc.backend = r::Backend::Null;
    limited_desc.prefer_native = false;
    limited_desc.frames_in_flight = 2;
    limited_desc.limit_profile = "mali-g52";
    auto dev = null_device(), limited = r::create_device(limited_desc);
    JAGE_CHECK(dev != nullptr && limited != nullptr);
    if (dev == nullptr || limited == nullptr) { jage::shaders::set_cache_directory(saved); return; }
    std::vector<r::ShaderBinding> vb, fb, rb;
    r::record_pipelines(true);
    std::unique_ptr<r::ShaderObject> vs = r::testing::flat_shader(*dev, target, "vsMain", r::ShaderStage::Vertex, vb), fs = r::testing::flat_shader(*dev, target, "fsMain", r::ShaderStage::Fragment, fb);
    JAGE_CHECK(vs != nullptr && fs != nullptr);
    if (vs == nullptr || fs == nullptr) { r::record_pipelines(false); jage::shaders::set_cache_directory(saved); return; }
    const r::VertexAttribute attribute{0, r::VertexFormat::Float3, 0, 0, "POSITION", 0};
    const r::VertexBufferLayout layout{12, false, false};
    const auto make = [&](const r::ShaderObject* f, std::uint32_t samples) {
        r::GraphicsPipelineDesc pd;
        pd.vertex = vs.get(); pd.fragment = f;
        pd.attributes = std::span<const r::VertexAttribute>(&attribute, 1);
        pd.vertex_buffers = std::span<const r::VertexBufferLayout>(&layout, 1);
        pd.samples = samples;
        return dev->create_graphics_pipeline(pd);
    };
    const r::PipelineHandle four = make(fs.get(), 4);
    const std::vector<std::uint8_t> four_alone = r::recorded_pipelines();
    std::unique_ptr<r::ShaderObject> ramp = r::testing::flat_shader(*dev, target, "fsAlphaRamp", r::ShaderStage::Fragment, rb);
    const r::PipelineHandle eight = make(fs.get(), 8), eight_ramp = ramp != nullptr ? make(ramp.get(), 8) : r::PipelineHandle{};
    r::record_pipelines(false);
    const std::vector<std::uint8_t> list = r::recorded_pipelines();
    const std::vector<std::uint8_t> taken = r::supported_pipeline_list(list, limited->capabilities());
    void* user = nullptr;
    const jage::core::DiagnosticSink before = jage::core::diagnostic_sink(&user);
    g_list_notes.clear();
    jage::core::set_diagnostic_sink(&collect_list_notes, nullptr);
    const std::size_t on_limited = r::replay_pipelines(*limited, list), kept_limited = limited->kept_ahead();
    const std::string notes = g_list_notes;
    g_list_notes.clear();
    auto full = null_device();
    const std::size_t on_full = full != nullptr ? r::replay_pipelines(*full, list) : 0, kept_full = full != nullptr ? full->kept_ahead() : 0;
    const std::string full_notes = g_list_notes;
    jage::core::set_diagnostic_sink(before, user);
    jage::shaders::set_cache_directory(saved);
    std::printf("    sample counts %#x: %zu of %zu listed taken, %zu replayed, %zu kept ahead (a device with every count: %zu and %zu): %s", limited->capabilities().sample_counts,
                r::pipeline_list_size(taken), r::pipeline_list_size(list), on_limited, kept_limited, on_full, kept_full, notes.empty() ? "no note\n" : notes.c_str());
    JAGE_CHECK(four.valid() && eight.valid() && eight_ramp.valid() && (limited->capabilities().sample_counts & 8u) == 0 && (limited->capabilities().sample_counts & 4u) != 0);
    // what the limited device takes is the 4-sample pipeline's list: the ramp shader of a left out pipeline went with it
    JAGE_CHECK(r::pipeline_list_size(list) == 3 && taken == four_alone && taken != list && r::supported_pipeline_list(list, dev->capabilities()) == list);
    JAGE_CHECK(on_limited == 1 && kept_limited == 1 && on_full == 3 && kept_full == 3);
    JAGE_CHECK(notes == "pipeline list: 2 listed pipelines ask for a sample count the device lacks and were left out\n" && full_notes.empty());
}

namespace {
// Records two descriptions on one device of `make`, replays the list on another and creates the shaders and the first description there twice.
jage::test::GpuRun hand_over(const std::function<std::unique_ptr<r::Device>()>& make, jage::shaders::Target target) {
    jage::test::GpuRun run;
    std::unique_ptr<r::Device> dev = make(), other = make();
    JAGE_CHECK(dev != nullptr && other != nullptr);
    if (dev == nullptr || other == nullptr) return run;
    const r::VertexAttribute attribute{0, r::VertexFormat::Float3, 0, 0, "POSITION", 0};
    const r::VertexBufferLayout layout{12, false, false};
    const auto describe = [&](const r::ShaderObject* vs, const r::ShaderObject* fs, r::Format format) {
        r::GraphicsPipelineDesc pd;
        pd.vertex = vs;
        pd.fragment = fs;
        pd.attributes = std::span<const r::VertexAttribute>(&attribute, 1);
        pd.vertex_buffers = std::span<const r::VertexBufferLayout>(&layout, 1);
        pd.color_formats[0] = format;
        pd.name = "ahead";
        return pd;
    };
    std::vector<r::ShaderBinding> vb, fb, ovb, ofb;
    r::record_pipelines(true);
    std::unique_ptr<r::ShaderObject> vs = r::testing::flat_shader(*dev, target, "vsMain", r::ShaderStage::Vertex, vb), fs = r::testing::flat_shader(*dev, target, "fsMain", r::ShaderStage::Fragment, fb);
    JAGE_CHECK(vs != nullptr && fs != nullptr);
    if (vs == nullptr || fs == nullptr) { r::record_pipelines(false); return run; }
    for (const r::Format format : {r::Format::RGBA8Unorm, r::Format::RGBA16Float}) {
        const r::PipelineHandle p = dev->create_graphics_pipeline(describe(vs.get(), fs.get(), format));
        JAGE_CHECK(p.valid());
        dev->destroy(p);
    }
    r::record_pipelines(false);
    const std::vector<std::uint8_t> list = r::recorded_pipelines();
    const std::size_t made = r::replay_pipelines(*other, list);
    const std::size_t kept_after_replay = other->kept_ahead();
    // the replay's shaders go to the first create of the same key, entry and bindings: neither counted nor noted
    const auto shaders_made = [] { const r::CompileStats c = r::compile_stats(); return c.shaders_from_library + c.shaders_from_source; };
    r::note_objects(true);
    (void)r::take_noted_objects();
    const std::uint64_t shaders_before = shaders_made();
    std::unique_ptr<r::ShaderObject> ovs = r::testing::flat_shader(*other, target, "vsMain", r::ShaderStage::Vertex, ovb), ofs = r::testing::flat_shader(*other, target, "fsMain", r::ShaderStage::Fragment, ofb);
    const std::uint64_t shaders_taken = shaders_made() - shaders_before;
    std::size_t shaders_noted = 0;
    for (const r::NotedObject& o : r::take_noted_objects()) shaders_noted += o.kind == "shader" ? 1u : 0u;
    std::vector<r::ShaderBinding> avb;
    std::unique_ptr<r::ShaderObject> avs = r::testing::flat_shader(*other, target, "vsMain", r::ShaderStage::Vertex, avb);
    const std::uint64_t shaders_again = shaders_made() - shaders_before - shaders_taken;
    JAGE_CHECK(ovs != nullptr && ofs != nullptr && avs != nullptr);
    if (ovs == nullptr || ofs == nullptr || avs == nullptr) { r::note_objects(false); return run; }
    JAGE_CHECK(shaders_taken == 0 && shaders_noted == 0 && shaders_again == 1);
    const r::GraphicsPipelineDesc first = describe(ovs.get(), ofs.get(), r::Format::RGBA8Unorm);
    const std::uint64_t before = r::compile_stats().pipelines;
    const r::PipelineHandle taken = other->create_graphics_pipeline(first);
    const std::uint64_t after_taken = r::compile_stats().pipelines;
    const std::size_t kept_after_take = other->kept_ahead();
    std::size_t noted = 0;
    for (const r::NotedObject& o : r::take_noted_objects()) noted += o.kind == "pipeline" ? 1u : 0u;
    const r::PipelineHandle again = other->create_graphics_pipeline(first);
    const std::uint64_t after_again = r::compile_stats().pipelines;
    r::note_objects(false);
    std::printf("    %.*s: %zu listed, %zu made ahead; the first create made %llu pipelines and noted %zu, the second made %llu\n", static_cast<int>(r::backend_name(other->capabilities().backend).size()),
                r::backend_name(other->capabilities().backend).data(), r::pipeline_list_size(list), made, static_cast<unsigned long long>(after_taken - before), noted,
                static_cast<unsigned long long>(after_again - after_taken));
    JAGE_CHECK(made == 2 && kept_after_replay == 2 && kept_after_take == 1);
    JAGE_CHECK(taken.valid() && after_taken == before && noted == 0);
    JAGE_CHECK(again.valid() && again != taken && after_again == after_taken + 1);
    other->destroy(taken);
    other->destroy(again);
    other->wait_idle();
    dev->wait_idle();
    run.errors = other->gpu_errors() + dev->gpu_errors();
    run.recovery = other->gpu_recovery_errors() + dev->gpu_recovery_errors();
    return run;
}
}  // namespace

// A list begun again while its last submit still runs records at once: its old work keeps what it uses until it completes, no wait.
JAGE_TEST(null, a_list_begun_again_while_its_last_submit_runs_does_not_wait) {
    std::unique_ptr<r::Device> dev = jage::test::try_create_native_device();
    if (!jage::test::require_graphics_device(dev != nullptr, "a list begun again while its last submit runs")) return;
    if (!dev->capabilities().async_compute) {
        std::printf("    %s: graphics and compute share one queue, the held graphics submit would hold the compute signal behind it: skipped\n",
                    std::string(r::backend_name(dev->capabilities().backend)).c_str());
        return;
    }
    const std::uint64_t compute_now = dev->submit(r::QueueType::Compute, {});
    dev->wait(r::QueueType::Compute, compute_now);
    // the list's submit waits on the GPU for a compute value nothing has signalled yet
    dev->queue_wait(r::QueueType::Graphics, r::QueueType::Compute, compute_now + 1);
    r::CommandList* list = dev->create_command_list(r::QueueType::Graphics, "begun-again");
    JAGE_CHECK(list != nullptr);
    if (list == nullptr) return;
    list->begin();
    list->end();
    r::CommandList* lists[] = {list};
    const std::uint64_t held = dev->submit(r::QueueType::Graphics, lists);
    std::atomic<bool> recorded{false};
    std::thread again([&] {
        list->begin();
        list->end();
        recorded.store(true, std::memory_order_release);
    });
    const std::int64_t start = jage::platform::monotonic_ns();
    while (!recorded.load(std::memory_order_acquire) && jage::platform::monotonic_ns() - start < 2'000'000'000) jage::platform::sleep_ns(1'000'000);
    const bool without_wait = recorded.load(std::memory_order_acquire);
    const bool still_held = dev->completed_value(r::QueueType::Graphics) < held;
    const std::uint64_t release = dev->submit(r::QueueType::Compute, {});  // lets the held submit run, and a list that waited end
    again.join();
    std::printf("    the list was recorded again %s, its last submit %s\n", without_wait ? "at once" : "only after its last submit ran", still_held ? "still held" : "already done");
    JAGE_CHECK(release == compute_now + 1 && still_held && without_wait);
    const std::uint64_t second = dev->submit(r::QueueType::Graphics, lists);
    dev->wait(r::QueueType::Graphics, second);
    dev->wait_idle();
    dev->destroy_command_list(list);
}

// A GPU-bound frame begins a render graph's lists again, one a pass, while the last frame's submit runs: none of the 40 waits inside the frame.
JAGE_TEST(null, a_frame_that_begins_forty_lists_again_while_their_submit_runs_waits_for_none) {
    std::unique_ptr<r::Device> dev = jage::test::try_create_native_device();
    if (!jage::test::require_graphics_device(dev != nullptr, "forty lists begun again while their submit runs")) return;
    if (!dev->capabilities().async_compute) {
        std::printf("    %s: graphics and compute share one queue, the held graphics submit would hold the compute signal behind it: skipped\n",
                    std::string(r::backend_name(dev->capabilities().backend)).c_str());
        return;
    }
    constexpr std::size_t kLists = 40;
    const std::uint64_t compute_now = dev->submit(r::QueueType::Compute, {});
    dev->wait(r::QueueType::Compute, compute_now);
    dev->queue_wait(r::QueueType::Graphics, r::QueueType::Compute, compute_now + 1);
    std::vector<r::CommandList*> lists;
    for (std::size_t i = 0; i < kLists; ++i) {
        r::CommandList* list = dev->create_command_list(r::QueueType::Graphics, "pass-" + std::to_string(i));
        JAGE_CHECK(list != nullptr);
        if (list == nullptr) break;
        list->begin();
        list->end();
        lists.push_back(list);
    }
    const std::uint64_t held = dev->submit(r::QueueType::Graphics, lists);
    // a list that waits would wait for good: the guard lets the held submit run after two seconds
    std::atomic<bool> recorded{false}, released{false};
    std::thread guard([&] {
        const std::int64_t start = jage::platform::monotonic_ns();
        while (!recorded.load(std::memory_order_acquire) && jage::platform::monotonic_ns() - start < 2'000'000'000) jage::platform::sleep_ns(1'000'000);
        if (!recorded.load(std::memory_order_acquire)) { (void)dev->submit(r::QueueType::Compute, {}); released.store(true, std::memory_order_release); }
    });
    dev->begin_frame();
    for (r::CommandList* list : lists) { list->begin(); list->end(); }
    recorded.store(true, std::memory_order_release);
    const r::FrameStats stats = dev->frame_stats();
    const bool still_held = dev->completed_value(r::QueueType::Graphics) < held;
    guard.join();
    if (!released.load(std::memory_order_acquire)) (void)dev->submit(r::QueueType::Compute, {});
    const std::uint64_t again = dev->submit(r::QueueType::Graphics, lists);
    dev->end_frame();
    dev->wait(r::QueueType::Graphics, again);
    std::printf("    %zu lists begun again with %u GPU waits in the frame, their last submit %s\n", lists.size(), stats.gpu_waits, still_held ? "still held" : "already done");
    JAGE_CHECK(lists.size() == kLists && stats.gpu_waits == 0 && still_held);
    dev->wait_idle();
    for (r::CommandList* list : lists) dev->destroy_command_list(list);
}

// The loader's replay hands each pipeline to the first create of its description, uncounted, on every backend; the second create makes one,
// and the pipeline never taken goes with its device.
JAGE_TEST(null, a_pipeline_made_ahead_is_handed_to_the_first_create_of_its_description) {
    const jage::test::TempDir cache_tmp_1("rhi-ahead", false);
    const std::string& cache = cache_tmp_1.path();
    const std::string saved = jage::shaders::cache_directory();
    jage::shaders::set_cache_directory(cache);
    std::unique_ptr<r::Device> native = jage::test::try_create_native_device();
    const bool has_native = native != nullptr;
    const jage::shaders::Target target = has_native ? r::shader_target(*native) : jage::shaders::Target::Spirv;
    native.reset();
    (void)hand_over([] { return null_device(); }, target);
    if (jage::test::require_graphics_device(has_native, "native ahead-of-time pipeline hand-over"))
        jage::test::expect_clean_gpu([target] { return hand_over([] { return r::create_device(r::DeviceDesc{}); }, target); });
    jage::shaders::set_cache_directory(saved);
    (void)jage::platform::remove_directory(cache);
}

// A described pipeline is listed before it is made, and its replay hands it to the first get, uncounted.
JAGE_TEST(null, a_described_pipeline_is_listed_and_its_replay_hands_it_to_the_first_get) {
    const jage::test::TempDir cache_tmp_1("rhi-described", false);
    const std::string saved = jage::shaders::cache_directory();
    jage::shaders::set_cache_directory(cache_tmp_1.path());
    std::unique_ptr<r::Device> dev = null_device();
    JAGE_CHECK(dev != nullptr);
    if (dev == nullptr) { jage::shaders::set_cache_directory(saved); return; }
    std::vector<r::ShaderBinding> vb, fb;
    r::record_pipelines(true);
    std::unique_ptr<r::ShaderObject> vs = r::testing::flat_shader(*dev, jage::shaders::Target::Spirv, "vsMain", r::ShaderStage::Vertex, vb),
                                     fs = r::testing::flat_shader(*dev, jage::shaders::Target::Spirv, "fsMain", r::ShaderStage::Fragment, fb);
    JAGE_CHECK(vs != nullptr && fs != nullptr);
    if (vs == nullptr || fs == nullptr) { r::record_pipelines(false); jage::shaders::set_cache_directory(saved); return; }
    r::GraphicsPipelineDesc pd;
    pd.vertex = vs.get();
    pd.fragment = fs.get();
    pd.color_formats[0] = r::Format::RGBA8Unorm;
    pd.name = "described";
    r::LazyPipeline lazy;
    lazy.describe(*dev, pd);
    const std::vector<std::uint8_t> described = r::described_pipelines(), recorded = r::recorded_pipelines();
    const std::size_t listed = r::pipeline_list_size(described), recorded_count = r::pipeline_list_size(recorded);
    JAGE_CHECK(r::made_graphics_pipelines().empty());  // no driver took what is only described
    std::size_t replayed = 0;
    {
        const r::UncountedCompiles beside_play;
        replayed = r::replay_pipelines(*dev, r::subtract_pipeline_lists(r::merge_pipeline_lists(described, recorded), recorded), nullptr, {}, r::ReplayPart::Pipelines);
    }
    const std::uint64_t before = r::compile_stats().pipelines;
    const bool made = lazy.get().valid();
    const std::uint64_t counted = r::compile_stats().pipelines - before;
    const std::size_t kept = dev->kept_ahead();
    r::record_pipelines(false);
    std::printf("    %zu described, %zu recorded, %zu replayed; the first get made it %s, counted %llu, %zu still kept\n", listed, recorded_count, replayed, made ? "valid" : "invalid",
                static_cast<unsigned long long>(counted), kept);
    JAGE_CHECK(listed == 1 && recorded_count == 0 && replayed == 1);
    JAGE_CHECK(made && counted == 0 && kept == 0 && r::made_graphics_pipelines().size() == 1);
    lazy.release();
    jage::shaders::set_cache_directory(saved);
}

// A replay split in two: the shaders kept ahead first, then the pipelines from shaders of their own, which leave the kept ones to play.
JAGE_TEST(null, a_replay_of_the_pipelines_alone_leaves_the_shaders_kept_ahead_to_the_first_create) {
    const jage::test::TempDir cache_tmp_1("rhi-ahead-split", false);
    const std::string saved = jage::shaders::cache_directory();
    jage::shaders::set_cache_directory(cache_tmp_1.path());
    std::unique_ptr<r::Device> dev = null_device(), other = null_device();
    JAGE_CHECK(dev != nullptr && other != nullptr);
    if (dev == nullptr || other == nullptr) { jage::shaders::set_cache_directory(saved); return; }
    const jage::shaders::Target target = jage::shaders::Target::Spirv;
    std::vector<r::ShaderBinding> vb, fb, ovb, ofb;
    r::record_pipelines(true);
    std::unique_ptr<r::ShaderObject> vs = r::testing::flat_shader(*dev, target, "vsMain", r::ShaderStage::Vertex, vb), fs = r::testing::flat_shader(*dev, target, "fsMain", r::ShaderStage::Fragment, fb);
    JAGE_CHECK(vs != nullptr && fs != nullptr);
    if (vs != nullptr && fs != nullptr) {
        r::GraphicsPipelineDesc pd;
        pd.vertex = vs.get();
        pd.fragment = fs.get();
        pd.color_formats[0] = r::Format::RGBA8Unorm;
        pd.name = "split";
        const r::PipelineHandle p = dev->create_graphics_pipeline(pd);
        JAGE_CHECK(p.valid());
        dev->destroy(p);
    }
    r::record_pipelines(false);
    const std::vector<std::uint8_t> list = r::recorded_pipelines();
    const std::size_t from_shaders = r::replay_pipelines(*other, list, nullptr, {}, r::ReplayPart::Shaders);
    const std::size_t kept_after_shaders = other->kept_ahead();
    const std::size_t from_pipelines = r::replay_pipelines(*other, list, nullptr, {}, r::ReplayPart::Pipelines);
    const std::size_t kept_after_pipelines = other->kept_ahead();
    const auto shaders_made = [] { const r::CompileStats c = r::compile_stats(); return c.shaders_from_library + c.shaders_from_source; };
    const std::uint64_t before = shaders_made();
    std::unique_ptr<r::ShaderObject> ovs = r::testing::flat_shader(*other, target, "vsMain", r::ShaderStage::Vertex, ovb), ofs = r::testing::flat_shader(*other, target, "fsMain", r::ShaderStage::Fragment, ofb);
    const std::uint64_t made_by_play = shaders_made() - before;
    std::printf("    shaders part: %zu pipelines, %zu kept; pipelines part: %zu made, %zu kept; play's shaders made %llu\n", from_shaders, kept_after_shaders, from_pipelines, kept_after_pipelines,
                static_cast<unsigned long long>(made_by_play));
    JAGE_CHECK(from_shaders == 0 && kept_after_shaders == 0);
    JAGE_CHECK(from_pipelines == 1 && kept_after_pipelines == 1);
    JAGE_CHECK(ovs != nullptr && ofs != nullptr && made_by_play == 0);
    jage::shaders::set_cache_directory(saved);
}

// flat.slang for a D3D target keeps its reflected kinds: the push block and four table views, 16 root DWORDs over both stages
JAGE_TEST(null, flat_shader_keeps_the_reflected_binding_kinds) {
    auto dev = null_device();
    std::vector<r::ShaderBinding> vb, fb;
    const auto vs = r::testing::flat_shader(*dev, jage::shaders::Target::Hlsl, "vsMain", r::ShaderStage::Vertex, vb);
    const auto fs = r::testing::flat_shader(*dev, jage::shaders::Target::Hlsl, "fsMain", r::ShaderStage::Fragment, fb);
    JAGE_CHECK(vs != nullptr && fs != nullptr);
    for (const std::vector<r::ShaderBinding>* list : {&vb, &fb}) {
        std::uint32_t push = 0, tables = 0;
        for (const r::ShaderBinding& b : *list) {
            if (b.name == "gPush") {
                JAGE_CHECK(b.kind == r::BindingKind::ConstantBuffer && b.slot == 0 && b.size == 32);
                ++push;
            } else {
                JAGE_CHECK(b.kind == r::BindingKind::StorageBuffer);
                ++tables;
            }
        }
        JAGE_CHECK(push == 1 && tables == 4);
    }
    JAGE_CHECK(r::root_signature_dwords(vb) == 16 && r::root_signature_dwords(vb, fb) == 16);
}

// A compiler service that died under a request is tried once more: a library the same, a pipeline without its archives or, where GPU
// validation runs, without that validation; any other error is final.
JAGE_TEST(null, a_dead_compiler_service_is_retried_a_pipeline_without_its_archives) {
    const std::string_view died = "Compilation failed due to an interrupted connection: XPC_ERROR_CONNECTION_INTERRUPTED. This error occurred after multiple retries.";
    JAGE_CHECK(r::compile_retry(died, true) == r::CompileRetry::WithoutArchives);
    JAGE_CHECK(r::compile_retry(died, false) == r::CompileRetry::Same);
    JAGE_CHECK(r::compile_retry("create_graphics_pipeline: XPC_ERROR_CONNECTION_INTERRUPTED", true) == r::CompileRetry::WithoutArchives);
    JAGE_CHECK(r::compile_retry(died, true, true) == r::CompileRetry::WithoutValidation && r::compile_retry(died, false, true) == r::CompileRetry::Same);
    JAGE_CHECK(r::compile_retry("program_source:12:5: error: use of undeclared identifier 'x'", true, true) == r::CompileRetry::None);
    JAGE_CHECK(r::compile_retry("program_source:12:5: error: use of undeclared identifier 'x'", true) == r::CompileRetry::None);
    JAGE_CHECK(r::compile_retry("program_source:12:5: error: use of undeclared identifier 'x'", false) == r::CompileRetry::None);
    JAGE_CHECK(r::compile_retry("", true) == r::CompileRetry::None && r::compile_retry("", false) == r::CompileRetry::None);
}

// At most 12 parameter-block buffers per pipeline; the push block and bindless tables do not count.
JAGE_TEST(null, parameter_buffer_cap_and_bindless_windows) {
    auto dev = null_device();
    JAGE_CHECK(r::kMaxParameterBuffers == 12 && r::kBindlessWindowHandles == 8192 && r::kBindlessWindowBytes == 65536);
    const r::Capabilities& caps = dev->capabilities();
    JAGE_CHECK(r::bindless_window(8191, caps) == 0 && r::bindless_window(8192, caps) == 1 && r::bindless_window(65535, caps) == 7);
    static const char* const names[] = {"p0", "p1", "p2", "p3", "p4", "p5", "p6", "p7", "p8", "p9", "p10", "p11", "p12", "p13"};
    auto bindings = [](std::uint32_t first, std::uint32_t count) {
        std::vector<r::ShaderBinding> v;
        v.push_back(r::ShaderBinding{"gPush", r::BindingKind::ConstantBuffer, 0, 0, 16, false});
        v.push_back(r::ShaderBinding{"gTextures", r::BindingKind::StorageBuffer, 0, 1, 0, false});
        v.push_back(r::ShaderBinding{"gTexturesCube", r::BindingKind::StorageBuffer, 0, 2, 0, false});
        v.push_back(r::ShaderBinding{"gSamplers", r::BindingKind::ConstantBuffer, 0, 3, 65536, false});
        v.push_back(r::ShaderBinding{"gBuffers", r::BindingKind::StorageBuffer, 0, 4, 0, false});
        for (std::uint32_t i = first; i < first + count; ++i) v.push_back(r::ShaderBinding{names[i], i % 2 == 0 ? r::BindingKind::StorageBuffer : r::BindingKind::ConstantBuffer, 0, 5 + i, 16, false});
        return v;
    };
    const std::uint8_t code[] = {1, 2, 3, 4};
    const std::vector<r::ShaderBinding> twelve = bindings(0, 12), thirteen = bindings(0, 13);
    JAGE_CHECK(r::parameter_buffer_count(twelve) == 12 && r::parameter_buffer_count(thirteen) == 13);
    r::ShaderDesc sd; sd.stage = r::ShaderStage::Vertex; sd.code = code; sd.code_hash = 1; sd.name = "cap";
    sd.bindings = twelve;
    auto ok = dev->create_shader(sd);
    JAGE_CHECK(ok != nullptr);
    const std::uint64_t errors = jage::core::diagnostic_counts().error;
    sd.bindings = thirteen;
    JAGE_CHECK(dev->create_shader(sd) == nullptr);  // a clear error, in every mode
    JAGE_CHECK(jage::core::diagnostic_counts().error == errors + 1);
    // a pipeline: 7 in the vertex stage, 7 in the fragment stage, 2 shared: 12 pass, 7 + 7 distinct fail
    const std::vector<r::ShaderBinding> vs7 = bindings(0, 7), fs7 = bindings(5, 7), fs7b = bindings(7, 7);
    r::ShaderDesc vd; vd.stage = r::ShaderStage::Vertex; vd.code = code; vd.code_hash = 2; vd.bindings = vs7;
    r::ShaderDesc fd; fd.stage = r::ShaderStage::Fragment; fd.code = code; fd.code_hash = 3; fd.bindings = fs7;
    r::ShaderDesc fdb = fd; fdb.code_hash = 4; fdb.bindings = fs7b;
    auto v = dev->create_shader(vd), f = dev->create_shader(fd), fb = dev->create_shader(fdb);
    JAGE_CHECK(v && f && fb && r::parameter_buffer_count(vs7, fs7) == 12 && r::parameter_buffer_count(vs7, fs7b) == 14);
    r::GraphicsPipelineDesc pd; pd.vertex = v.get(); pd.fragment = f.get();
    JAGE_CHECK(dev->create_graphics_pipeline(pd).valid());
    pd.fragment = fb.get();
    JAGE_CHECK(!dev->create_graphics_pipeline(pd).valid());
    // bindless windows: inside the tables pass, beyond them are reported
    r::CommandList* cl = dev->create_command_list(r::QueueType::Graphics);
    cl->begin();
    const std::uint64_t before = jage::core::diagnostic_counts().error;
    cl->set_bindless_window(7, 7);  // 65536 textures and buffers by default: windows 0 to 7
    JAGE_CHECK(jage::core::diagnostic_counts().error == before);
    cl->set_bindless_window(8, 0);
    JAGE_CHECK(jage::core::diagnostic_counts().error == before + 1);
    cl->end();
    dev->destroy_command_list(cl);
}

// A shader masks a table index into the table's fixed size: a device holds at most one entry fewer, so kInvalidBindless masks to an entry never handed out.
JAGE_TEST(null, a_table_larger_than_its_mask_is_cut_so_the_invalid_index_masks_to_an_unused_entry) {
    r::DeviceDesc d;
    d.backend = r::Backend::Null;
    d.prefer_native = false;
    d.bindless_textures = 1u << 20;
    d.bindless_buffers = 1u << 20;
    d.bindless_samplers = 1u << 16;
    auto dev = r::create_device(d);
    JAGE_CHECK(dev != nullptr && dev->capabilities().bindless_textures == r::kBindlessTableTextures - 1);
    JAGE_CHECK((r::kInvalidBindless & (r::kBindlessTableTextures - 1)) == dev->capabilities().bindless_textures);
    r::DeviceDesc small = d;
    small.bindless_textures = 3 * r::kBindlessWindowHandles;
    JAGE_CHECK(r::create_device(small)->capabilities().bindless_textures == 3 * r::kBindlessWindowHandles);
}

// Global indices fill 1..global-1 behind the device's white texture at 0 and spill into window 0; aliases give a texture an index in another window.
JAGE_TEST(null, bindless_global_range_windows_and_aliases) {
    r::DeviceDesc d;
    d.backend = r::Backend::Null;
    d.prefer_native = false;
    d.validation = true;
    d.frames_in_flight = 1;
    d.bindless_textures = 3 * r::kBindlessWindowHandles;  // three windows
    d.bindless_global = 4;
    auto dev = r::create_device(d);
    JAGE_CHECK(dev->capabilities().bindless_global == 4 && dev->capabilities().bindless_textures == 3 * r::kBindlessWindowHandles);
    r::TextureDesc g; g.usage = r::TextureUsage::Sampled | r::TextureUsage::Bindless;
    r::TextureDesc w = g; w.residency = r::BindlessResidency::Window;
    std::vector<r::TextureHandle> globals;
    JAGE_CHECK(dev->bindless_free(r::kBindlessGlobalWindow) == 3);  // the device's white texture holds index 0
    for (int i = 0; i < 3; ++i) globals.push_back(dev->create_texture(g));
    for (int i = 0; i < 3; ++i) JAGE_CHECK(dev->bindless_index(globals[static_cast<std::size_t>(i)]) == static_cast<std::uint32_t>(i + 1));
    const r::TextureHandle spill = dev->create_texture(g);  // the global range is full: window 0's private part
    JAGE_CHECK(dev->bindless_index(spill) == 4 && dev->bindless_free(r::kBindlessGlobalWindow) == 0);
    const r::TextureHandle mat = dev->create_texture(w);
    const std::uint32_t mi = dev->bindless_index(mat);
    JAGE_CHECK(mi == 5 && r::bindless_window(mi, dev->capabilities()) == 0);
    // a global index serves every window; a window texture gets one alias per other window, made once
    JAGE_CHECK(dev->bindless_alias(1, 2) == 1);
    const std::uint32_t a1 = dev->bindless_alias(mi, 1);
    JAGE_CHECK(a1 == r::kBindlessWindowHandles + 4 && dev->bindless_alias(mi, 1) == a1 && dev->bindless_alias(a1, 1) == a1 && dev->bindless_alias(a1, 0) == mi);
    JAGE_CHECK(dev->bindless_free(1) == r::kBindlessWindowHandles - 4 - 1);
    JAGE_CHECK(dev->bindless_alias(mi, r::kBindlessGlobalWindow) == r::kInvalidBindless);  // no global entry left
    JAGE_CHECK(dev->bindless_alias(12345678u, 1) == r::kInvalidBindless);
    // destroying the texture frees its aliases (after the frame fence)
    dev->begin_frame();
    dev->destroy(mat);
    dev->end_frame();
    dev->begin_frame(); dev->end_frame();
    dev->begin_frame(); dev->end_frame();
    JAGE_CHECK(dev->bindless_free(1) == r::kBindlessWindowHandles - 4);
    dev->destroy(globals[1]);
    dev->begin_frame(); dev->end_frame();
    dev->begin_frame(); dev->end_frame();
    const r::TextureHandle again = dev->create_texture(w);
    JAGE_CHECK(r::bindless_window(dev->bindless_index(again), dev->capabilities()) == 0);
    JAGE_CHECK(dev->bindless_alias(dev->bindless_index(again), r::kBindlessGlobalWindow) == 2);  // the freed global entry
}

// A texture replaced under the index its materials hold: the index and its aliases move, and a hundred replacements use no more entries than one.
JAGE_TEST(null, a_rebound_index_and_its_aliases_read_the_new_texture_and_replacements_use_no_entries) {
    r::DeviceDesc d;
    d.backend = r::Backend::Null;
    d.prefer_native = false;
    d.validation = true;
    d.frames_in_flight = 1;
    d.bindless_textures = 2 * r::kBindlessWindowHandles;
    d.bindless_global = 4;
    auto dev = r::create_device(d);
    r::TextureDesc w; w.usage = r::TextureUsage::Sampled | r::TextureUsage::Bindless; w.residency = r::BindlessResidency::Window;
    const r::TextureHandle first = dev->create_texture(w);
    const std::uint32_t held = dev->bindless_index(first);
    const std::uint32_t alias = dev->bindless_alias(held, 1);
    JAGE_CHECK(alias != r::kInvalidBindless && r::bindless_window(alias, dev->capabilities()) == 1);
    const std::uint32_t free0 = dev->bindless_free(0), free1 = dev->bindless_free(1);
    r::TextureHandle live = first;
    for (int round = 0; round < 100; ++round) {
        const r::TextureHandle next = dev->create_texture(w);
        JAGE_CHECK(dev->rebind_bindless(held, next));
        // the index and the window alias the materials hold stay theirs; the new texture's own primary is never handed out
        JAGE_CHECK(dev->bindless_alias(held, 0) == held && dev->bindless_alias(dev->bindless_index(next), 0) == held);
        JAGE_CHECK(dev->bindless_alias(alias, 1) == alias && dev->bindless_alias(held, 1) == alias);
        dev->begin_frame();
        dev->destroy(live);
        dev->end_frame();
        for (int f = 0; f < 2; ++f) { dev->begin_frame(); dev->end_frame(); }
        live = next;
    }
    // the first replacement costs the live texture's own primary for good, the 99 after it nothing
    JAGE_CHECK(dev->bindless_free(0) == free0 - 1 && dev->bindless_free(1) == free1);
    JAGE_CHECK(!dev->rebind_bindless(held, r::TextureHandle{}) && !dev->rebind_bindless(123456u, live));
    dev->begin_frame();
    dev->destroy(live);
    dev->end_frame();
    for (int f = 0; f < 2; ++f) { dev->begin_frame(); dev->end_frame(); }
    JAGE_CHECK(dev->bindless_free(0) == free0 + 1 && dev->bindless_free(1) == free1 + 1);  // the last texture frees every index it gathered
}

// The table entries a rebind writes: every moved index holds the new texture's 8 bytes, mirrored when global; the target's own primary is never handed out.
JAGE_TEST(null, a_rebind_copies_the_new_entry_into_every_moved_index) {
    std::vector<std::uint8_t> memory(static_cast<std::size_t>(2 * r::kBindlessWindowHandles) * 8, 0);
    r::BindlessTable table;
    table.reset(2 * r::kBindlessWindowHandles, 4, memory.data());
    const auto entry = [&](std::uint32_t i) { std::uint64_t v = 0; std::memcpy(&v, memory.data() + static_cast<std::size_t>(i) * 8, 8); return v; };
    const auto write = [&](std::uint32_t i, std::uint64_t v) { table.write(i, &v); };
    const std::uint32_t held = table.allocate(r::BindlessResidency::Window);
    write(held, 0x1111);
    const std::uint32_t alias = table.alias(held, 1);
    const std::uint32_t global = table.allocate(r::BindlessResidency::Global);
    write(global, 0x3333);
    const std::uint32_t next = table.allocate(r::BindlessResidency::Window);
    write(next, 0x2222);
    JAGE_CHECK(entry(alias) == 0x1111 && table.rebind(held, next));
    JAGE_CHECK(entry(held) == 0x2222 && entry(alias) == 0x2222 && entry(next) == 0x2222);
    JAGE_CHECK(table.alias(next, 0) == held && table.alias(held, 1) == alias);
    // a global index moved onto another texture is rewritten in every window's mirror too
    const std::uint32_t other = table.allocate(r::BindlessResidency::Window);
    write(other, 0x4444);
    JAGE_CHECK(table.rebind(global, other) && entry(global) == 0x4444 && entry(global + r::kBindlessWindowHandles) == 0x4444);
    // the second rebind leaves the first target's primary to its texture, which frees it alone
    const std::uint32_t third = table.allocate(r::BindlessResidency::Window);
    write(third, 0x5555);
    JAGE_CHECK(table.rebind(held, third) && entry(held) == 0x5555 && entry(alias) == 0x5555 && entry(next) == 0x2222);
    const std::uint32_t free_before = table.free_in(0);
    table.release(next);
    JAGE_CHECK(table.free_in(0) == free_before + 1 && table.alias(held, 0) == held);
}

// Two readers of one texture under an index each: a rebind of one moves it and its aliases alone, and each goes back by itself.
JAGE_TEST(null, a_shared_index_is_rebound_and_returned_alone) {
    std::vector<std::uint8_t> memory(static_cast<std::size_t>(2 * r::kBindlessWindowHandles) * 8, 0);
    r::BindlessTable table;
    table.reset(2 * r::kBindlessWindowHandles, 4, memory.data());
    const auto entry = [&](std::uint32_t i) { std::uint64_t v = 0; std::memcpy(&v, memory.data() + static_cast<std::size_t>(i) * 8, 8); return v; };
    const auto write = [&](std::uint32_t i, std::uint64_t v) { table.write(i, &v); };
    const std::uint32_t texture = table.allocate(r::BindlessResidency::Window), next = table.allocate(r::BindlessResidency::Window);
    write(texture, 0x1111);
    write(next, 0x2222);
    const std::uint32_t before = table.free_in(0);
    const std::uint32_t one = table.share(texture, r::BindlessResidency::Window), two = table.share(texture, r::BindlessResidency::Window);
    const std::uint32_t alias = table.alias(one, 1), other = table.alias(two, 1);
    JAGE_CHECK(one != texture && two != texture && one != two && alias != other && entry(one) == 0x1111 && entry(two) == 0x1111 && entry(alias) == 0x1111);
    JAGE_CHECK(table.rebind(one, next) && entry(one) == 0x2222 && entry(alias) == 0x2222);
    JAGE_CHECK(entry(texture) == 0x1111 && entry(two) == 0x1111 && entry(other) == 0x1111);
    // the texture goes: the index its other reader holds stays that reader's until it returns it; the moved one goes with the texture it moved to
    table.release(texture);
    JAGE_CHECK(table.alias(two, 1) == other && table.free_in(0) == before - 1);
    table.release(two);
    table.release(next);
    JAGE_CHECK(table.free_in(0) == before + 2 && table.share(next, r::BindlessResidency::Window) == r::kInvalidBindless);
    const std::uint32_t global = table.allocate(r::BindlessResidency::Global);
    write(global, 0x3333);
    const std::uint32_t mirrored = table.share(global, r::BindlessResidency::Global);
    JAGE_CHECK(mirrored < 4 && entry(mirrored) == 0x3333 && entry(mirrored + r::kBindlessWindowHandles) == 0x3333);
}

// Bug: a texture slots window answered a global texture's alias request with the global index, which a slots draw reads as white
// unless its pass declared it; it now gets an alias of its own in the window, while a table device's windows mirror the global range.
JAGE_TEST(null, a_slots_window_gives_a_global_texture_an_alias_of_its_own) {
    constexpr std::uint32_t kGlobal = 256, kSlots = 16, kWindows = 8, kCapacity = kGlobal + kSlots * kWindows;
    std::vector<std::uint8_t> memory(static_cast<std::size_t>(kCapacity) * 8, 0);
    r::BindlessTable table;
    table.reset(kCapacity, kGlobal, memory.data(), kSlots, kSlots, kGlobal);
    const auto entry = [&](std::uint32_t i) { std::uint64_t v = 0; std::memcpy(&v, memory.data() + static_cast<std::size_t>(i) * 8, 8); return v; };
    const std::uint32_t global = table.allocate(r::BindlessResidency::Global);
    const std::uint64_t value = 0x6666;
    table.write(global, &value);
    const std::uint32_t free2 = table.free_in(2);
    const std::uint32_t alias = table.alias(global, 2);
    std::printf("    global %u, its alias for window 2: %u (window %u)\n", global, alias, table.window_of(alias));
    JAGE_CHECK(global < kGlobal && alias != global && table.window_of(alias) == 2 && entry(alias) == value && table.free_in(2) == free2 - 1);
    JAGE_CHECK(table.alias(global, 2) == alias && table.alias(alias, 2) == alias);
    JAGE_CHECK(table.alias(alias, r::kBindlessGlobalWindow) == global && table.alias(global, r::kBindlessGlobalWindow) == global);
    table.release_window(2);
    JAGE_CHECK(table.free_in(2) == free2 && entry(alias) == 0 && entry(global) == value);
    r::BindlessTable mirrored;
    mirrored.reset(2 * r::kBindlessWindowHandles, 4, nullptr);
    const std::uint32_t g = mirrored.allocate(r::BindlessResidency::Global);
    JAGE_CHECK(mirrored.alias(g, 1) == g);
}

JAGE_TEST(null, the_texture_pool_leaves_window_zero_empty_even_when_full) {
    r::BindlessTable table;
    table.reset(256 + 2 * 16, 256, nullptr, 16, 16, 256);
    for (int i = 0; i < 16; ++i)
        JAGE_CHECK(table.window_of(table.allocate(r::BindlessResidency::Window)) == 1);
    JAGE_CHECK(table.allocate(r::BindlessResidency::Window) == r::kInvalidBindless);
    JAGE_CHECK(table.free_in(0) == 16);
}

// A texture read with two samplers on texture slots takes two entries of one window, both freed with the window.
JAGE_TEST(null, a_second_alias_in_a_slots_window_is_an_entry_of_its_own) {
    constexpr std::uint32_t kGlobal = 256, kSlots = 16, kWindows = 8, kCapacity = kGlobal + kSlots * kWindows;
    std::vector<std::uint8_t> memory(static_cast<std::size_t>(kCapacity) * 8, 0);
    r::BindlessTable table;
    table.reset(kCapacity, kGlobal, memory.data(), kSlots, kSlots, kGlobal);
    const auto entry = [&](std::uint32_t i) { std::uint64_t v = 0; std::memcpy(&v, memory.data() + static_cast<std::size_t>(i) * 8, 8); return v; };
    const std::uint32_t texture = table.allocate(r::BindlessResidency::Window);
    const std::uint64_t value = 0x7777;
    table.write(texture, &value);
    const std::uint32_t free3 = table.free_in(3);
    const std::uint32_t first = table.alias(texture, 3), second = table.alias_again(first, 3);
    std::printf("    window 3: alias %u, second alias %u\n", first, second);
    JAGE_CHECK(first != r::kInvalidBindless && second != r::kInvalidBindless && first != second);
    JAGE_CHECK(table.window_of(second) == 3 && entry(second) == value && table.free_in(3) == free3 - 2);
    JAGE_CHECK(table.alias(texture, 3) == first);
    table.release_window(3);
    JAGE_CHECK(table.free_in(3) == free3 && entry(first) == 0 && entry(second) == 0);
}

// Bug: material records read texture index 0 as "none", so index 0 must stay the white texture while other textures come and go.
// ASTC's footprints per format, the capability query of a device that samples every format, and copies in whole blocks at every mip.
JAGE_TEST(null, block_formats_name_their_footprints_and_copy_whole_blocks) {
    struct Footprint { r::Format format; std::uint32_t w, h; bool srgb; };
    const Footprint astc[] = {{r::Format::ASTC4x4Unorm, 4, 4, false}, {r::Format::ASTC4x4Srgb, 4, 4, true}, {r::Format::ASTC5x5Unorm, 5, 5, false}, {r::Format::ASTC5x5Srgb, 5, 5, true},
                              {r::Format::ASTC6x6Unorm, 6, 6, false}, {r::Format::ASTC6x6Srgb, 6, 6, true}, {r::Format::ASTC8x8Unorm, 8, 8, false}, {r::Format::ASTC8x8Srgb, 8, 8, true}};
    auto dev = null_device();
    for (const Footprint& f : astc) {
        JAGE_CHECK(r::format_is_astc(f.format) && !r::format_is_etc2(f.format) && r::format_is_compressed(f.format) && r::format_bytes_per_block(f.format) == 16);
        JAGE_CHECK(r::format_block_width(f.format) == f.w && r::format_block_height(f.format) == f.h && r::format_name(f.format).ends_with("-srgb") == f.srgb);
        JAGE_CHECK(dev->supports_format(f.format, r::TextureUsage::Sampled) && !dev->supports_format(f.format, r::TextureUsage::RenderTarget) && !dev->supports_format(f.format, r::TextureUsage::Storage));
    }
    struct EtcInfo { r::Format format; std::uint32_t bytes; bool srgb; };
    const EtcInfo etc[] = {{r::Format::Etc2Rgb8Srgb, 8, true}, {r::Format::Etc2Rgb8Unorm, 8, false}, {r::Format::Etc2Rgba8Srgb, 16, true},
                           {r::Format::Etc2Rgba8Unorm, 16, false}, {r::Format::EacR11Unorm, 8, false}, {r::Format::EacRg11Unorm, 16, false}};
    for (const EtcInfo& f : etc) {
        JAGE_CHECK(r::format_is_etc2(f.format) && !r::format_is_astc(f.format) && r::format_is_compressed(f.format) && !r::format_is_integer(f.format) && r::format_bytes_per_block(f.format) == f.bytes);
        JAGE_CHECK(r::format_block_width(f.format) == 4 && r::format_block_height(f.format) == 4 && r::format_is_srgb(f.format) == f.srgb);
        JAGE_CHECK(dev->supports_format(f.format, r::TextureUsage::Sampled | r::TextureUsage::SampledLinear) && !dev->supports_format(f.format, r::TextureUsage::RenderTarget) && !dev->supports_format(f.format, r::TextureUsage::Storage));
    }
    JAGE_CHECK(r::format_block_width(r::Format::BC7Srgb) == 4 && r::format_block_height(r::Format::BC1Srgb) == 4 && !r::format_is_astc(r::Format::BC7Srgb) && !r::format_is_etc2(r::Format::BC7Srgb));
    JAGE_CHECK(r::format_block_width(r::Format::RGBA8Unorm) == 1 && r::format_block_height(r::Format::RGBA16Float) == 1);
    // 29x13 is no multiple of any footprint; the chain runs down to 1x1, so the last mips are a single partial block
    std::string error;
    for (const r::Format f : {r::Format::ASTC4x4Srgb, r::Format::ASTC5x5Unorm, r::Format::ASTC6x6Srgb, r::Format::ASTC8x8Unorm,
                              r::Format::Etc2Rgb8Srgb, r::Format::Etc2Rgba8Srgb, r::Format::EacR11Unorm, r::Format::EacRg11Unorm,
                              r::Format::BC7Unorm, r::Format::RGBA8Unorm})
        JAGE_CHECK(r::testing::block_upload_round_trips(*dev, f, 29, 13, error));
}

JAGE_TEST(null, a_device_keeps_a_white_texture_at_bindless_index_zero_while_textures_come_and_go) {
    auto dev = null_device();
    JAGE_CHECK(dev->bindless_alias(0, r::kBindlessGlobalWindow) == 0);  // index 0 names a live texture on a fresh device
    r::TextureDesc g; g.usage = r::TextureUsage::Sampled | r::TextureUsage::Bindless;
    for (int round = 0; round < 3; ++round) {
        std::vector<r::TextureHandle> textures;
        for (int i = 0; i < 40; ++i) textures.push_back(dev->create_texture(g));
        for (const r::TextureHandle t : textures) JAGE_CHECK(dev->bindless_index(t) != 0);
        for (const r::TextureHandle t : textures) dev->destroy(t);
        for (int f = 0; f < 3; ++f) { dev->begin_frame(); dev->end_frame(); }  // the freed entries are released after the frames in flight
        JAGE_CHECK(dev->bindless_alias(0, r::kBindlessGlobalWindow) == 0);
    }
}

JAGE_TEST(null, parallel_recording_and_validation_catches_misuse) {
    auto dev = null_device();
    dev->begin_frame();  // the counters are per frame: the device's white texture upload at creation is not this frame's
    std::vector<r::CommandList*> lists;
    for (int i = 0; i < 8; ++i) lists.push_back(dev->create_command_list(r::QueueType::Compute));
    r::TextureDesc td; td.width = 8; td.height = 8; td.usage = r::TextureUsage::RenderTarget;
    std::vector<jage::test::Thread> threads;
    for (r::CommandList* cl : lists) threads.emplace_back([cl] {
        cl->begin();
        cl->push_marker("pass");
        r::ComputePassDesc cp;
        cl->begin_compute_pass(cp);
        cl->end_compute_pass();
        cl->pop_marker();
        cl->end();
    });
    for (auto& t : threads) t.join();
    const std::uint64_t fence = dev->submit(r::QueueType::Compute, lists);
    JAGE_CHECK(fence == 1 && dev->frame_stats().command_lists == 8);
    // misuse: a draw outside a pass is reported, not executed
    const std::uint64_t errors_before = jage::core::diagnostic_counts().error;
    r::CommandList* g = dev->create_command_list(r::QueueType::Graphics);
    g->begin();
    g->draw(3, 1, 0, 0);
    g->end();
    JAGE_CHECK(jage::core::diagnostic_counts().error == errors_before + 1);
    for (r::CommandList* cl : lists) dev->destroy_command_list(cl);
    dev->destroy_command_list(g);
}

// A Transient texture is made only as an attachment without bytes and attached only without Load and Store (manual 08, "Transient attachments").
JAGE_TEST(null, a_transient_texture_with_bytes_a_sampled_use_a_load_or_a_store_is_rejected) {
    auto dev = null_device();
    dev->begin_frame();
    const std::uint64_t errors_before = jage::core::diagnostic_counts().error;
    r::TextureDesc td;
    td.width = td.height = 4;
    td.usage = r::TextureUsage::RenderTarget | r::TextureUsage::Transient;
    const std::vector<std::uint8_t> bytes(64, 0);
    JAGE_CHECK(!dev->create_texture(td, bytes).valid());
    r::TextureDesc sampled = td;
    sampled.usage |= r::TextureUsage::Sampled;
    JAGE_CHECK(!dev->create_texture(sampled).valid());
    const r::TextureHandle t = dev->create_texture(td);
    JAGE_CHECK(t.valid() && jage::core::diagnostic_counts().error == errors_before + 2);
    r::CommandList* g = dev->create_command_list(r::QueueType::Graphics);
    g->begin();
    r::RenderPassDesc p;
    p.color_count = 1;
    p.colors[0].texture = t;
    p.colors[0].store = r::StoreOp::DontCare;
    g->begin_render_pass(p);
    g->end_render_pass();
    JAGE_CHECK(jage::core::diagnostic_counts().error == errors_before + 2);
    p.colors[0].store = r::StoreOp::Store;
    g->begin_render_pass(p);
    p.colors[0].store = r::StoreOp::DontCare;
    p.colors[0].load = r::LoadOp::Load;
    g->begin_render_pass(p);
    JAGE_CHECK(jage::core::diagnostic_counts().error == errors_before + 4);
    g->end();
    dev->destroy_command_list(g);
    r::TextureDesc rw;
    rw.width = rw.height = 4;
    rw.format = r::Format::R32Float;
    rw.usage = r::TextureUsage::Storage | r::TextureUsage::StorageRead | r::TextureUsage::Sampled;
    const r::TextureHandle rwt = dev->create_texture(rw, bytes);
    JAGE_CHECK(rwt.valid() && jage::core::diagnostic_counts().error == errors_before + 4);
    dev->destroy(rwt);
    dev->destroy(t);
    dev->end_frame();
}

// The Vulkan device's sub-allocation of a memory block: aligned first fit, and freed neighbours merge back into one range.
JAGE_TEST(null, a_memory_block_hands_out_aligned_ranges_and_merges_freed_neighbours) {
    r::BlockAllocator block(1024);
    const std::uint64_t a = block.allocate(100, 64), b = block.allocate(100, 256), c = block.allocate(300, 4);
    JAGE_CHECK(a == 0 && b == 256 && c == 356);
    JAGE_CHECK(block.used() == 500 && block.live_ranges() == 3);
    // the gap below the 256-aligned range stays free and takes a small range
    JAGE_CHECK(block.allocate(50, 4) == 100);
    JAGE_CHECK(block.allocate(2000, 1) == r::BlockAllocator::kNoRange && block.allocate(0, 1) == r::BlockAllocator::kNoRange && block.allocate(8, 3) == r::BlockAllocator::kNoRange);
    JAGE_CHECK(block.free(b) && !block.free(b) && !block.free(7));
    JAGE_CHECK(block.free(a) && block.free(100));
    // 0 to 356 is one range again, so 356 bytes fit at offset 0
    JAGE_CHECK(block.free_ranges() == 2 && block.largest_free() == 1024 - 656);
    JAGE_CHECK(block.allocate(356, 4) == 0);
    JAGE_CHECK(block.free(0) && block.free(c));
    JAGE_CHECK(block.used() == 0 && block.live_ranges() == 0 && block.free_ranges() == 1 && block.largest_free() == 1024);
}

// TextureRange against a texture's mips and layers (a cube's faces count, a 3D texture has one), the checks of set_parameter_texture, the storage
// floor the null device answers, and the parameter texture caps of create_shader.
JAGE_TEST(null, storage_ranges_resolve_and_parameter_textures_are_checked) {
    r::TextureDesc cube;
    cube.type = r::TextureType::TextureCube;
    cube.width = cube.height = 16;
    cube.mips = 5;
    cube.layers = 2;
    r::TextureRange out;
    JAGE_CHECK(r::texture_layers(cube) == 12);
    JAGE_CHECK(r::resolve_range(cube, r::TextureRange{}, out) && out.mips == 5 && out.layers == 12 && r::whole_range(cube, out));
    JAGE_CHECK(r::resolve_range(cube, r::TextureRange{2, 1, 6, r::kRemaining}, out) && out.mip == 2 && out.mips == 1 && out.layer == 6 && out.layers == 6 && !r::whole_range(cube, out));
    JAGE_CHECK(!r::resolve_range(cube, r::TextureRange{5, 1}, out) && !r::resolve_range(cube, r::TextureRange{0, 6}, out) && !r::resolve_range(cube, r::TextureRange{0, 1, 12, 1}, out));
    r::TextureDesc volume;
    volume.type = r::TextureType::Texture3D;
    volume.width = volume.height = volume.depth = 8;
    volume.mips = 4;
    volume.usage = r::TextureUsage::Storage;
    JAGE_CHECK(r::texture_layers(volume) == 1 && r::resolve_range(volume, r::TextureRange{1, 1}, out) && out.layers == 1);
    JAGE_CHECK(r::parameter_texture_error(volume, r::BindingKind::StorageTexture, out).empty());
    JAGE_CHECK(r::parameter_texture_error(volume, r::BindingKind::StorageTexture, r::TextureRange{0, 2, 0, 1}).find("one mip") != std::string::npos);
    JAGE_CHECK(r::parameter_texture_error(volume, r::BindingKind::Texture, out).find("no Sampled usage") != std::string::npos);
    r::TextureDesc srgb;
    srgb.format = r::Format::RGBA8Srgb;
    srgb.usage = r::TextureUsage::Storage | r::TextureUsage::Sampled;
    JAGE_CHECK(r::parameter_texture_error(srgb, r::BindingKind::StorageTexture, r::TextureRange{0, 1, 0, 1}).find("cannot write") != std::string::npos);
    JAGE_CHECK(r::parameter_texture_error(srgb, r::BindingKind::Sampler, r::TextureRange{0, 1, 0, 1}).find("neither") != std::string::npos);

    r::DeviceDesc dd;
    dd.backend = r::Backend::Null;
    dd.prefer_native = false;
    dd.validation = true;
    std::unique_ptr<r::Device> dev = r::create_device(dd);
    JAGE_CHECK(dev != nullptr && dev->capabilities().storage_textures);
    if (dev == nullptr) return;
    JAGE_CHECK(dev->supports_format(r::Format::R32Float, r::TextureUsage::Storage | r::TextureUsage::StorageRead));
    JAGE_CHECK(dev->supports_format(r::Format::RGBA16Float, r::TextureUsage::Storage) && !dev->supports_format(r::Format::RGBA16Float, r::TextureUsage::Storage | r::TextureUsage::StorageRead));
    JAGE_CHECK(!dev->supports_format(r::Format::R16Unorm, r::TextureUsage::Storage) && dev->supports_format(r::Format::R16Unorm, r::TextureUsage::Sampled | r::TextureUsage::SampledLinear));
    JAGE_CHECK(!dev->supports_format(r::Format::RG16Unorm, r::TextureUsage::Storage) && dev->supports_format(r::Format::RG16Unorm, r::TextureUsage::Sampled | r::TextureUsage::SampledLinear));
    JAGE_CHECK(!dev->supports_format(r::Format::RGBA16Unorm, r::TextureUsage::Storage) && dev->supports_format(r::Format::RGBA16Unorm, r::TextureUsage::Sampled | r::TextureUsage::SampledLinear));
    JAGE_CHECK(!dev->supports_format(r::Format::R16Unorm, r::TextureUsage::SampledLinear) && !dev->supports_format(r::Format::RGBA8Uint, r::TextureUsage::Sampled | r::TextureUsage::SampledLinear));
    JAGE_CHECK(r::format_bytes_per_block(r::Format::R16Unorm) == 2 && r::format_bytes_per_block(r::Format::RG16Unorm) == 4 && r::format_bytes_per_block(r::Format::RGBA16Unorm) == 8);
    JAGE_CHECK(r::format_name(r::Format::R16Unorm) == "r16-unorm" && r::format_name(r::Format::RG16Unorm) == "rg16-unorm" && r::format_name(r::Format::RGBA16Unorm) == "rgba16-unorm");
    JAGE_CHECK(!dev->supports_format(r::Format::RGBA8Srgb, r::TextureUsage::Storage) && !dev->supports_format(r::Format::R32Float, r::TextureUsage::StorageRead));
    r::TextureDesc td;
    td.format = r::Format::RGBA16Float;
    td.width = td.height = 8;
    td.mips = 4;
    td.usage = r::TextureUsage::Sampled | r::TextureUsage::Storage;
    const r::TextureHandle tex = dev->create_texture(td);
    td.usage = r::TextureUsage::Sampled;
    const r::TextureHandle sampled = dev->create_texture(td);
    r::CommandList* cl = dev->create_command_list(r::QueueType::Compute, "storage-checks");
    cl->begin();
    const std::uint64_t errors = jage::core::diagnostic_counts().error;
    cl->set_parameter_texture(r::BindingKind::StorageTexture, 0, tex, r::TextureRange{1, 1});  // outside a pass
    r::ComputePassDesc cp;
    cl->begin_compute_pass(cp);
    cl->set_parameter_texture(r::BindingKind::StorageTexture, 0, tex, r::TextureRange{1, 1});
    cl->set_parameter_texture(r::BindingKind::Texture, 1, tex, r::TextureRange{0, 1});
    JAGE_CHECK(jage::core::diagnostic_counts().error == errors + 1);
    cl->set_parameter_texture(r::BindingKind::StorageTexture, 0, sampled, r::TextureRange{1, 1});  // no Storage usage
    cl->set_parameter_texture(r::BindingKind::StorageTexture, 0, tex, r::TextureRange{});          // four mips
    cl->set_parameter_texture(r::BindingKind::Texture, 0, tex, r::TextureRange{4, 1});             // beyond the last mip
    cl->set_parameter_texture(r::BindingKind::Texture, r::kParameterTextureSlotLimit, tex, r::TextureRange{});
    JAGE_CHECK(jage::core::diagnostic_counts().error == errors + 5);
    cl->end_compute_pass();
    const r::TextureBarrier inside[] = {{tex, r::ResourceState::Common, r::ResourceState::ShaderWrite, r::TextureRange{3, 1}}};
    cl->barrier(inside, {});
    const r::TextureBarrier outside[] = {{tex, r::ResourceState::Common, r::ResourceState::ShaderWrite, r::TextureRange{4, 1}}};
    cl->barrier(outside, {});
    JAGE_CHECK(jage::core::diagnostic_counts().error == errors + 6);
    cl->end();
    dev->destroy_command_list(cl);

    // eight parameter textures pass and nine fail, four storage textures in a stage pass and five fail; a name both stages declare counts once
    const auto textures = [](std::uint32_t first, std::uint32_t n, std::uint32_t storage) {
        static std::vector<std::string> names;
        if (names.empty()) for (int i = 0; i < 32; ++i) names.push_back("gTex" + std::to_string(i));
        std::vector<r::ShaderBinding> v;
        for (std::uint32_t i = 0; i < n; ++i) v.push_back(r::ShaderBinding{names[first + i], i < storage ? r::BindingKind::StorageTexture : r::BindingKind::Texture, 0, first + i, 0, i < storage});
        return v;
    };
    const std::uint8_t code[] = {1, 2, 3, 4};
    r::ShaderDesc sd; sd.stage = r::ShaderStage::Compute; sd.code = code; sd.code_hash = 11; sd.name = "texture-cap";
    const std::vector<r::ShaderBinding> eight = textures(0, 8, 4), nine = textures(0, 9, 0), five = textures(0, 5, 5);
    sd.bindings = eight;
    JAGE_CHECK(dev->create_shader(sd) != nullptr);
    const std::uint64_t cap_errors = jage::core::diagnostic_counts().error;
    sd.bindings = nine;
    JAGE_CHECK(dev->create_shader(sd) == nullptr);
    sd.bindings = five;
    JAGE_CHECK(dev->create_shader(sd) == nullptr);
    JAGE_CHECK(jage::core::diagnostic_counts().error == cap_errors + 2);
    // D3D12's 64 root DWORDs hold for a pipeline's two stages together: 54 each, 70 for both (push 32, three table views, 12 buffers, 8 textures)
    const auto stage = [](const char* prefix) {
        static std::deque<std::string> names;  // the bindings' names stay where they are
        std::vector<r::ShaderBinding> v{{"gPush", r::BindingKind::ConstantBuffer, 0, 0, 128, false}, {"gTextures", r::BindingKind::StorageBuffer, 0, 1, 0, false},
                                        {"gSamplers", r::BindingKind::StorageBuffer, 0, 2, 0, false}, {"gBuffers", r::BindingKind::StorageBuffer, 0, 3, 0, false}};
        for (std::uint32_t i = 0; i < 10; ++i) names.push_back(std::string(prefix) + std::to_string(i));
        for (std::uint32_t i = 0; i < 6; ++i) v.push_back(r::ShaderBinding{names[names.size() - 10 + i], r::BindingKind::StorageBuffer, 0, 4 + i, 0, false});
        for (std::uint32_t i = 6; i < 10; ++i) v.push_back(r::ShaderBinding{names[names.size() - 10 + i], r::BindingKind::Texture, 0, 4 + i, 0, false});
        return v;
    };
    const std::vector<r::ShaderBinding> vb = stage("gVert"), fb = stage("gFrag");
    JAGE_CHECK(r::root_signature_dwords(vb) == 54 && r::root_signature_dwords(fb) == 54 && r::root_signature_dwords(vb, fb) == 70);
    r::ShaderDesc vd; vd.stage = r::ShaderStage::Vertex; vd.code = code; vd.code_hash = 12; vd.name = "root-vs"; vd.bindings = vb;
    r::ShaderDesc fd; fd.stage = r::ShaderStage::Fragment; fd.code = code; fd.code_hash = 13; fd.name = "root-fs"; fd.bindings = fb;
    const std::unique_ptr<r::ShaderObject> vso = dev->create_shader(vd), fso = dev->create_shader(fd);
    JAGE_CHECK(vso != nullptr && fso != nullptr);
    r::GraphicsPipelineDesc pd;
    pd.vertex = vso.get();
    pd.fragment = fso.get();
    pd.color_count = 1;
    pd.color_formats[0] = r::Format::RGBA8Unorm;
    pd.name = "root-budget";
    const std::uint64_t root_errors = jage::core::diagnostic_counts().error;
    JAGE_CHECK(!dev->create_graphics_pipeline(pd).valid() && jage::core::diagnostic_counts().error == root_errors + 1);
    dev->destroy(tex);
    dev->destroy(sampled);
}

// Bug: TerrainPush was 40 bytes on Metal and 48 on Vulkan, so the CPU block left the Vulkan block's last words unwritten; a short push fails on every backend.
JAGE_TEST(null, a_push_shorter_than_the_pipelines_push_block_is_refused) {
    const std::vector<r::ShaderBinding> vb{{"gPush", r::BindingKind::ConstantBuffer, 0, 0, 48, false}}, fb{{"gPush", r::BindingKind::PushConstants, 0, 0, 32, false}, {"gOther", r::BindingKind::ConstantBuffer, 0, 1, 64, false}};
    JAGE_CHECK(r::push_block_bytes(vb) == 48 && r::push_block_bytes(fb) == 32 && r::push_block_bytes(fb, vb) == 48 && r::push_block_bytes({}) == 0);
    auto dev = null_device();
    const std::uint8_t code[] = {1, 2, 3, 4};
    r::ShaderDesc sd; sd.stage = r::ShaderStage::Compute; sd.code = code; sd.code_hash = 21; sd.name = "push-48"; sd.bindings = vb;
    const std::unique_ptr<r::ShaderObject> cs = dev->create_shader(sd);
    JAGE_CHECK(cs != nullptr);
    if (cs == nullptr) return;
    r::ComputePipelineDesc cd;
    cd.compute = cs.get();
    cd.name = "push-48";
    const r::PipelineHandle pipe = dev->create_compute_pipeline(cd);
    r::CommandList* cl = dev->create_command_list(r::QueueType::Compute, "push-checks");
    cl->begin();
    cl->begin_compute_pass(r::ComputePassDesc{});
    cl->set_pipeline(pipe);
    const std::uint32_t words[12] = {};
    const jage::test::ValidationMessagesExpected expected;
    const std::uint64_t errors = jage::core::diagnostic_counts().error, pushes = jage::core::short_pushes();
    cl->push_constants(std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t*>(words), 48));
    JAGE_CHECK(jage::core::diagnostic_counts().error == errors);
    cl->push_constants(std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t*>(words), 40));
    JAGE_CHECK(jage::core::diagnostic_counts().error == errors + 1 && jage::core::short_pushes() == pushes + 1);
    cl->end_compute_pass();
    cl->end();
    dev->destroy_command_list(cl);
    dev->destroy(pipe);
}

JAGE_TEST(null, a_vulkan_device_without_descriptor_indexing_takes_fixed_tables_and_names_what_it_lacks) {
    r::DeviceFacts f;  // a Mali-G52 MC2, driver r49p1
    f.vulkan = true;
    f.vulkan_api = r::make_version(1, 3, 278);
    f.dynamic_rendering = f.synchronization2 = f.timeline_semaphore = f.host_query_reset = f.maintenance4 = true;
    f.sampled_image_array_dynamic_indexing = f.storage_buffer_array_dynamic_indexing = true;
    f.sampled_images = 256; f.samplers = 128; f.storage_buffers = 35; f.storage_images = 21; f.stage_resources = 570; f.bound_sets = 7;
    const std::span<const r::DeviceClass> vulkan = r::backend_classes(r::Backend::Vulkan);
    JAGE_CHECK(r::strongest_class(f, vulkan) == r::DeviceClass::Vk13Bounded);
    const r::BoundedTables bifrost = r::bounded_table_sizes(f);
    JAGE_CHECK(bifrost.textures == 248 && bifrost.samplers == 128 && bifrost.buffers == 16);
    JAGE_CHECK(r::missing_requirements(r::DeviceClass::Heap, f) ==
               "runtimeDescriptorArray (no, needs yes), descriptorBindingPartiallyBound (no, needs yes), descriptorBindingSampledImageUpdateAfterBind (no, needs yes), "
               "descriptorBindingStorageBufferUpdateAfterBind (no, needs yes), descriptorBindingUpdateUnusedWhilePending (no, needs yes)");
    r::DeviceFacts heap = f;
    heap.runtime_descriptor_array = heap.partially_bound = heap.sampled_image_update_after_bind = heap.storage_buffer_update_after_bind = heap.update_unused_while_pending = true;
    JAGE_CHECK(r::strongest_class(heap, vulkan) == r::DeviceClass::Heap && r::missing_requirements(r::DeviceClass::Heap, heap).empty());
    JAGE_CHECK(r::meets_class(r::DeviceClass::Vk13Bounded, heap) && r::bounded_table_sizes(heap).textures == 248);
    r::DeviceFacts desktop = heap;  // a forced device takes the bounded class's sizes, whatever its own limits
    desktop.sampled_images = desktop.samplers = desktop.storage_buffers = desktop.storage_images = desktop.stage_resources = 1000000;
    const r::BoundedTables forced = r::bounded_table_sizes(desktop);
    JAGE_CHECK(forced.textures == 248 && forced.samplers == 128 && forced.buffers == 16);
    r::DeviceFacts tight = f;  // a stage's total comes off the textures
    tight.stage_resources = 400;
    JAGE_CHECK(r::bounded_table_sizes(tight).textures == 248 - (248 + 128 + 16 + 35 - 400) && r::meets_class(r::DeviceClass::Vk13Bounded, tight));
    tight.stage_resources = 190;
    JAGE_CHECK(r::strongest_class(tight, vulkan) == r::DeviceClass::None &&
               r::missing_requirements(r::DeviceClass::Vk13Bounded, tight) == "maxPerStageResources (190, needs room for 16 table textures)");
    r::DeviceFacts small = f;
    small.sampled_images = 16; small.storage_buffers = 19;
    const std::string short_limits = r::missing_requirements(r::DeviceClass::Vk13Bounded, small);
    JAGE_CHECK(r::strongest_class(small, vulkan) == r::DeviceClass::None);
    JAGE_CHECK(short_limits.find("maxPerStageDescriptorSampledImages (16, needs >= 256)") != std::string::npos &&
               short_limits.find("maxPerStageDescriptorStorageBuffers (19, needs >= 35)") != std::string::npos);
    r::DeviceFacts old = f;
    old.dynamic_rendering = old.maintenance4 = false;
    JAGE_CHECK(r::strongest_class(old, vulkan) == r::DeviceClass::None &&
               r::missing_requirements(r::DeviceClass::Vk13Bounded, old) == "dynamicRendering (no, needs yes), maintenance4 (no, needs yes)");
    old.storage_buffers = 8;  // a device below the floor still names its short limits
    JAGE_CHECK(r::missing_requirements(r::DeviceClass::Vk13Bounded, old).ends_with("maxPerStageDescriptorStorageBuffers (8, needs >= 35)"));
}

JAGE_TEST(null, a_table_that_is_all_global_takes_a_window_texture) {
    r::DeviceDesc d;
    d.backend = r::Backend::Null;
    d.prefer_native = false;
    d.bindless_textures = 8;
    d.bindless_global = 8;
    auto dev = r::create_device(d);
    r::TextureDesc w;
    w.usage = r::TextureUsage::Sampled | r::TextureUsage::Bindless;
    w.residency = r::BindlessResidency::Window;
    const r::TextureHandle t = dev->create_texture(w);
    JAGE_CHECK(t.valid() && dev->bindless_index(t) == 1);
    JAGE_CHECK(dev->bindless_alias(dev->bindless_index(t), 0) == 1 && dev->bindless_alias(1, r::kBindlessGlobalWindow) == 1);
    if (t.valid()) dev->destroy(t);
}

namespace {
// How many instructions of `op` a SPIR-V module holds, and with `operand` as its first operand when given.
std::size_t spirv_count(std::span<const std::uint32_t> words, std::uint32_t op, std::uint32_t operand = 0xFFFFFFFFu) {
    std::size_t n = 0;
    for (std::size_t at = 5; at < words.size() && (words[at] >> 16) != 0; at += words[at] >> 16)
        if ((words[at] & 0xFFFFu) == op && (operand == 0xFFFFFFFFu || words[at + 1] == operand)) ++n;
    return n;
}
}  // namespace

JAGE_TEST(null, the_descriptor_arrays_of_a_module_take_the_sizes_of_the_fixed_tables) {
    const std::string lib = jage::platform::join(jage::shaders::engine_library_path(), "rhi");
    const std::pair<std::uint32_t, std::uint32_t> sizes[3] = {{0u, 128u}, {2u, 248u}, {7u, 16u}};
    const struct { const char* file; const char* entry; jage::shaders::Stage stage; std::size_t arrays; } cases[] = {
        {"textured.slang", "fsMain", jage::shaders::Stage::Fragment, 2}, {"compute.slang", "csMain", jage::shaders::Stage::Compute, 1}, {"flat.slang", "fsMain", jage::shaders::Stage::Fragment, 0}};
    for (const auto& c : cases) {
        jage::shaders::CompileRequest req;
        req.source_path = jage::platform::join(lib, c.file);
        req.search_paths.push_back(lib);
        req.entry = c.entry;
        req.stage = c.stage;
        req.target = jage::shaders::Target::Spirv;
        const jage::shaders::CompileResult res = jage::shaders::compile(req);
        JAGE_CHECK(res.ok);
        if (!res.ok) continue;
        std::vector<std::uint32_t> words(res.code.size() / 4);
        std::memcpy(words.data(), res.code.data(), res.code.size());
        constexpr std::uint32_t kOpCapability = 17, kOpTypeArray = 28, kOpTypeRuntimeArray = 29, kRuntimeDescriptorArray = 5302;
        const std::size_t runtime_before = spirv_count(words, kOpTypeRuntimeArray), sized_before = spirv_count(words, kOpTypeArray);
        JAGE_CHECK((spirv_count(words, kOpCapability, kRuntimeDescriptorArray) == 1) == (c.arrays != 0));
        std::string why;
        const std::vector<std::uint32_t> out = r::size_descriptor_arrays(words, jage::shaders::kVulkanHeapSet, sizes, why);
        JAGE_CHECK(!out.empty() && why.empty());
        if (out.empty()) { jage::core::emit(jage::core::Severity::Info, "rhi", std::string(c.file) + ": " + why); continue; }
        JAGE_CHECK(spirv_count(out, kOpCapability, kRuntimeDescriptorArray) == 0 && spirv_count(out, 10) == 0);
        JAGE_CHECK(spirv_count(out, kOpCapability) == spirv_count(words, kOpCapability) - (c.arrays != 0 ? 1 : 0));  // a Mali-G52 refuses a module that names the dynamic indexing capabilities
        JAGE_CHECK(spirv_count(out, kOpTypeRuntimeArray) == runtime_before - c.arrays && spirv_count(out, kOpTypeArray) == sized_before + c.arrays);
        std::vector<std::uint8_t> bytes(out.size() * 4);
        std::memcpy(bytes.data(), out.data(), bytes.size());
        std::string diag;
        const bool valid = jage::shaders::validate_spirv(bytes, diag);
        JAGE_CHECK(valid);
        if (!valid) jage::core::emit(jage::core::Severity::Info, "rhi", std::string(c.file) + ": " + diag);
        if (c.arrays == 0) JAGE_CHECK(out == words);
    }
    std::string why;
    const std::pair<std::uint32_t, std::uint32_t> no_buffers[2] = {{0u, 120u}, {2u, 248u}};
    const std::uint32_t cut[3] = {0x07230203u, 0x00010300u, 0u};
    JAGE_CHECK(r::size_descriptor_arrays(cut, 2, no_buffers, why).empty() && !why.empty());
}

JAGE_TEST(null, capabilities_report_device_identity_and_driver_version) {
    r::DeviceDesc null_desc;
    null_desc.backend = r::Backend::Null;
    null_desc.prefer_native = false;
    const auto null_dev = r::create_device(null_desc);
    JAGE_CHECK(null_dev != nullptr);
    if (null_dev != nullptr) {
        const r::Capabilities& c = null_dev->capabilities();
        JAGE_CHECK(c.vendor_id == 0 && c.device_id == 0 && c.driver_version.empty());
    }
    r::DeviceDesc native_desc;
    native_desc.prefer_native = true;
    const auto dev = r::create_device(native_desc);
    if (dev == nullptr || dev->capabilities().backend == r::Backend::Null) return;
    const r::Capabilities& c = dev->capabilities();
    JAGE_CHECK(!c.device_name.empty() && !c.driver_version.empty());
    if (c.backend == r::Backend::Metal || c.backend == r::Backend::Gles) JAGE_CHECK(c.vendor_id == 0 && c.device_id == 0);
    else if (c.backend == r::Backend::D3D12 || c.backend == r::Backend::Vulkan) {
        JAGE_CHECK(c.vendor_id != 0);
        if (!c.software) JAGE_CHECK(c.device_id != 0);
    }
}

JAGE_TEST(null, a_command_list_can_be_renamed) {
    r::DeviceDesc dd;
    dd.backend = r::Backend::Null;
    dd.prefer_native = false;
    auto dev = r::create_device(dd);
    JAGE_CHECK(dev != nullptr);
    if (dev == nullptr) return;
    r::CommandList* cl = dev->create_command_list(r::QueueType::Graphics, "depth-pyramid-1");
    JAGE_CHECK(cl != nullptr && cl->name() == "depth-pyramid-1");
    if (cl == nullptr) return;
    cl->set_name("depth-normals");
    JAGE_CHECK(cl->name() == "depth-normals");
    cl->begin();
    cl->set_name("forward");
    JAGE_CHECK(cl->name() == "forward");
    cl->end();
    cl->set_name("");
    JAGE_CHECK(cl->name().empty());
    dev->destroy_command_list(cl);
}

JAGE_TEST(null, validation_reports_unset_declared_parameter_buffers) {
    struct Capture {
        std::string errors;
        static void on(const jage::core::Diagnostic& d, void* u, void*) {
            if (d.severity >= jage::core::Severity::Error && d.subsystem == "rhi") static_cast<Capture*>(u)->errors.append(d.message).append("\n");
        }
    };
    const auto make_pair = [](r::Device& dev, r::PipelineHandle& gfx, r::PipelineHandle& comp, r::TextureHandle& rt, r::BufferHandle& cb, r::BufferHandle& sb) {
        const std::uint8_t code[4] = {1, 2, 3, 4};
        const r::ShaderBinding vs_b[] = {{"gParams", r::BindingKind::ConstantBuffer, 0, 0, 16, false}};
        const r::ShaderBinding fs_b[] = {{"gParams", r::BindingKind::ConstantBuffer, 0, 0, 16, false}, {"gData", r::BindingKind::StorageBuffer, 0, 1, 0, false},
                                         {"gPush", r::BindingKind::PushConstants, 0, 2, 16, false}, {"gTextures", r::BindingKind::StorageBuffer, 1, 0, 0, false}};
        r::ShaderDesc vsd;
        vsd.stage = r::ShaderStage::Vertex; vsd.code = code; vsd.bindings = vs_b; vsd.code_hash = 0x3089'0001ull; vsd.name = "unset-vs";
        r::ShaderDesc fsd;
        fsd.stage = r::ShaderStage::Fragment; fsd.code = code; fsd.bindings = fs_b; fsd.code_hash = 0x3089'0002ull; fsd.name = "unset-fs";
        r::ShaderDesc csd;
        csd.stage = r::ShaderStage::Compute; csd.code = code; csd.bindings = fs_b; csd.code_hash = 0x3089'0003ull; csd.name = "unset-cs";
        auto vs = dev.create_shader(vsd), fs = dev.create_shader(fsd), cs = dev.create_shader(csd);
        r::GraphicsPipelineDesc gpd;
        gpd.vertex = vs.get(); gpd.fragment = fs.get(); gpd.color_count = 1; gpd.color_formats[0] = r::Format::RGBA8Unorm; gpd.name = "unset-gfx";
        gfx = dev.create_graphics_pipeline(gpd);
        r::ComputePipelineDesc cpd;
        cpd.compute = cs.get(); cpd.name = "unset-comp";
        comp = dev.create_compute_pipeline(cpd);
        r::TextureDesc td;
        td.width = td.height = 4; td.format = r::Format::RGBA8Unorm; td.usage = r::TextureUsage::RenderTarget; td.name = "unset-rt";
        rt = dev.create_texture(td);
        r::BufferDesc bd;
        bd.size = 64; bd.usage = r::BufferUsage::Constant; bd.memory = r::MemoryKind::Upload; bd.name = "unset-cb";
        cb = dev.create_buffer(bd);
        bd.usage = r::BufferUsage::Storage; bd.name = "unset-sb";
        sb = dev.create_buffer(bd);
    };

    auto dev = null_device(true);
    JAGE_CHECK(dev != nullptr);
    if (!dev) return;
    r::PipelineHandle gfx, comp;
    r::TextureHandle rt;
    r::BufferHandle cb, sb;
    make_pair(*dev, gfx, comp, rt, cb, sb);
    JAGE_CHECK(gfx.valid() && comp.valid() && rt.valid() && cb.valid() && sb.valid());

    r::RenderPassDesc rp;
    rp.color_count = 1;
    rp.colors[0].texture = rt;
    rp.colors[0].load = r::LoadOp::Clear;
    rp.colors[0].store = r::StoreOp::Store;

    r::CommandList* cl = dev->create_command_list(r::QueueType::Graphics, "unset-check");
    Capture cap;
    jage::core::set_diagnostic_listener(&Capture::on, &cap, nullptr);
    dev->begin_frame();
    cl->begin();
    cl->begin_render_pass(rp);
    cl->set_pipeline(gfx);
    cl->draw(3, 1, 0, 0);
    JAGE_CHECK(cap.errors.find("unset-gfx") != std::string::npos && cap.errors.find("gParams") != std::string::npos && cap.errors.find("gData") != std::string::npos);
    cap.errors.clear();
    cl->set_parameter_buffer(r::BindingKind::ConstantBuffer, 0, cb, 0);
    cl->draw(3, 1, 0, 0);
    JAGE_CHECK(cap.errors.find("gData") != std::string::npos && cap.errors.find("gParams") == std::string::npos);
    cap.errors.clear();
    cl->set_parameter_buffer(r::BindingKind::StorageBuffer, 1, sb, 0);
    cl->set_parameter_buffer(r::BindingKind::ConstantBuffer, r::kNoParameterSlot, cb, 0);  // a buffer the entry does not read
    cl->draw(3, 1, 0, 0);
    JAGE_CHECK(cap.errors.empty());
    // re-setting the pipeline resets bound parameter buffer state
    cl->set_pipeline(gfx);
    cl->draw(3, 1, 0, 0);
    JAGE_CHECK(cap.errors.find("gParams") != std::string::npos && cap.errors.find("gData") != std::string::npos);
    cl->end_render_pass();

    cap.errors.clear();
    cl->begin_compute_pass(r::ComputePassDesc{});
    cl->set_pipeline(comp);
    cl->dispatch(1, 1, 1);
    JAGE_CHECK(cap.errors.find("unset-comp") != std::string::npos && cap.errors.find("gParams") != std::string::npos && cap.errors.find("gData") != std::string::npos);
    cap.errors.clear();
    cl->set_parameter_buffer(r::BindingKind::ConstantBuffer, 0, cb, 0);
    cl->set_parameter_buffer(r::BindingKind::StorageBuffer, 1, sb, 0);
    cl->dispatch(1, 1, 1);
    JAGE_CHECK(cap.errors.empty());
    cl->end_compute_pass();
    cl->end();
    dev->submit(r::QueueType::Graphics, {&cl, 1});
    dev->end_frame();
    JAGE_CHECK(dev->frame_stats().draws == 1 && dev->frame_stats().dispatches == 1);
    jage::core::set_diagnostic_listener(nullptr, nullptr, nullptr);
    dev->destroy_command_list(cl);

    // validation off: no error is emitted for unset declared buffers
    auto unvalidated = null_device(false);
    JAGE_CHECK(unvalidated != nullptr);
    if (!unvalidated) return;
    r::PipelineHandle ugfx, ucomp;
    r::TextureHandle urt;
    r::BufferHandle ucb, usb;
    make_pair(*unvalidated, ugfx, ucomp, urt, ucb, usb);
    rp.colors[0].texture = urt;
    r::CommandList* ucl = unvalidated->create_command_list(r::QueueType::Graphics, "unset-unvalidated");
    cap.errors.clear();
    jage::core::set_diagnostic_listener(&Capture::on, &cap, nullptr);
    unvalidated->begin_frame();
    ucl->begin();
    ucl->begin_render_pass(rp);
    ucl->set_pipeline(ugfx);
    ucl->draw(3, 1, 0, 0);
    ucl->end_render_pass();
    ucl->end();
    unvalidated->submit(r::QueueType::Graphics, {&ucl, 1});
    unvalidated->end_frame();
    jage::core::set_diagnostic_listener(nullptr, nullptr, nullptr);
    JAGE_CHECK(cap.errors.empty() && unvalidated->frame_stats().draws == 1);
    unvalidated->destroy_command_list(ucl);
}

JAGE_TEST(null, memory_totals_follow_creates_and_deferred_releases) {
    namespace core = jage::core;
    auto dev = null_device(true);
    JAGE_CHECK(dev != nullptr);
    if (!dev) return;

    const auto check_matches_by_name = [&](const r::MemoryTotals& totals) {
        const std::vector<r::MemoryUse> rows = dev->memory_by_name();
        std::uint64_t live_tex = 0, live_buf = 0, def_bytes = 0;
        std::uint32_t tex_count = 0, buf_count = 0;
        for (const r::MemoryUse& u : rows) {
            if (u.deferred) {
                def_bytes += u.bytes;
            } else if (u.kind == r::MemoryUse::Kind::Texture) {
                live_tex += u.bytes;
                tex_count += u.count;
            } else {
                live_buf += u.bytes;
                buf_count += u.count;
            }
        }
        JAGE_CHECK(totals.texture_bytes == live_tex && totals.buffer_bytes == live_buf && totals.deferred_bytes == def_bytes);
        JAGE_CHECK(totals.textures == tex_count && totals.buffers == buf_count);
        JAGE_CHECK(dev->allocated_bytes() == totals.texture_bytes + totals.buffer_bytes + totals.deferred_bytes);
    };

    JAGE_CHECK(dev->memory_bytes_computed());
    const r::MemoryTotals base = dev->memory_totals();
    JAGE_CHECK(base.textures == 1 && base.texture_bytes == 4 && base.buffers == 0 && base.buffer_bytes == 0 && base.deferred_bytes == 0);
    check_matches_by_name(base);

    // Swapchain images are excluded from memory totals and memory_by_name.
    r::SwapchainDesc sd;
    sd.width = 64;
    sd.height = 64;
    sd.format = r::Format::RGBA8Unorm;
    const r::SwapchainHandle sc = dev->create_swapchain(sd);
    JAGE_CHECK(sc.valid());
    dev->resize_swapchain(sc, 128, 64);
    const r::MemoryTotals after_sc = dev->memory_totals();
    JAGE_CHECK(after_sc.textures == base.textures && after_sc.texture_bytes == base.texture_bytes && after_sc.deferred_bytes == 0);
    check_matches_by_name(after_sc);

    r::TextureDesc td_mip;
    td_mip.width = 64;
    td_mip.height = 64;
    td_mip.mips = 2;
    td_mip.format = r::Format::RGBA8Unorm;
    td_mip.usage = r::TextureUsage::Sampled;
    td_mip.name = "shared-name";
    const r::TextureHandle t_mip = dev->create_texture(td_mip);  // 64*64*4 + 32*32*4 = 20480

    r::TextureDesc td_unnamed;
    td_unnamed.width = 16;
    td_unnamed.height = 16;
    td_unnamed.format = r::Format::RGBA8Unorm;
    td_unnamed.usage = r::TextureUsage::Sampled;
    const r::TextureHandle t_unnamed = dev->create_texture(td_unnamed);  // 1024

    r::TextureDesc td_cube;
    td_cube.type = r::TextureType::TextureCube;
    td_cube.width = 8;
    td_cube.height = 8;
    td_cube.format = r::Format::RGBA8Unorm;
    td_cube.usage = r::TextureUsage::Sampled;
    td_cube.name = "sky-cube";
    const r::TextureHandle t_cube = dev->create_texture(td_cube);  // 8*8*4*6 = 1536

    r::BufferDesc bd1;
    bd1.size = 4096;
    bd1.memory = r::MemoryKind::Upload;
    bd1.name = "shared-name";
    const r::BufferHandle b1 = dev->create_buffer(bd1);

    r::BufferDesc bd2 = bd1;
    bd2.size = 2048;
    const r::BufferHandle b2 = dev->create_buffer(bd2);

    JAGE_CHECK(t_mip.valid() && t_unnamed.valid() && t_cube.valid() && b1.valid() && b2.valid());

    constexpr std::uint64_t kMipBytes = 20480;
    constexpr std::uint64_t kUnnamedBytes = 1024;
    constexpr std::uint64_t kCubeBytes = 1536;
    const r::MemoryTotals live = dev->memory_totals();
    JAGE_CHECK(live.textures == base.textures + 3 && live.texture_bytes == base.texture_bytes + kMipBytes + kUnnamedBytes + kCubeBytes);
    JAGE_CHECK(live.buffers == 2 && live.buffer_bytes == 6144 && live.deferred_bytes == 0);
    check_matches_by_name(live);

    const auto find_row = [](const std::vector<r::MemoryUse>& rows, std::string_view name, r::MemoryUse::Kind kind, bool deferred) -> const r::MemoryUse* {
        for (const r::MemoryUse& u : rows)
            if (u.name == name && u.kind == kind && u.deferred == deferred) return &u;
        return nullptr;
    };
    const std::vector<r::MemoryUse> live_rows = dev->memory_by_name();
    const r::MemoryUse* shared_tex = find_row(live_rows, "shared-name", r::MemoryUse::Kind::Texture, false);
    const r::MemoryUse* shared_buf = find_row(live_rows, "shared-name", r::MemoryUse::Kind::Buffer, false);
    const r::MemoryUse* unnamed_tex = find_row(live_rows, "(unnamed)", r::MemoryUse::Kind::Texture, false);
    JAGE_CHECK(shared_tex != nullptr && shared_tex->bytes == kMipBytes && shared_tex->count == 1);
    JAGE_CHECK(shared_buf != nullptr && shared_buf->bytes == 6144 && shared_buf->count == 2);
    JAGE_CHECK(unnamed_tex != nullptr && unnamed_tex->bytes == kUnnamedBytes && unnamed_tex->count == 1);

    // No-consumer check: end_frame emits no profiler counters when recording is off.
    const bool prev_always = core::profiler_always();
    core::set_profiler_always(false);
    core::reset();
    dev->begin_frame();
    dev->end_frame();
    {
        const core::Capture quiet = core::capture();
        bool saw_rhi = false;
        for (const core::CounterSample& s : quiet.counters)
            if (s.subsystem == "rhi") saw_rhi = true;
        JAGE_CHECK(!saw_rhi);
    }

    // With a consumer attached, destroy moves bytes into deferred and end_frame records counters with no allocations.
    {
        core::ProfilerConsumer consumer;
        core::reset();
        core::prepare_thread();
        dev->begin_frame();
        dev->destroy(t_mip);
        dev->destroy(b1);

        const r::MemoryTotals mid = dev->memory_totals();
        JAGE_CHECK(mid.textures == base.textures + 2 && mid.texture_bytes == base.texture_bytes + kUnnamedBytes + kCubeBytes);
        JAGE_CHECK(mid.buffers == 1 && mid.buffer_bytes == 2048);
        JAGE_CHECK(mid.deferred_bytes == kMipBytes + 4096);
        check_matches_by_name(mid);

        const std::vector<r::MemoryUse> mid_rows = dev->memory_by_name();
        const r::MemoryUse* def_tex = find_row(mid_rows, "shared-name", r::MemoryUse::Kind::Texture, true);
        const r::MemoryUse* def_buf = find_row(mid_rows, "shared-name", r::MemoryUse::Kind::Buffer, true);
        const r::MemoryUse* rem_buf = find_row(mid_rows, "shared-name", r::MemoryUse::Kind::Buffer, false);
        JAGE_CHECK(def_tex != nullptr && def_tex->bytes == kMipBytes && def_tex->count == 1);
        JAGE_CHECK(def_buf != nullptr && def_buf->bytes == 4096 && def_buf->count == 1);
        JAGE_CHECK(rem_buf != nullptr && rem_buf->bytes == 2048 && rem_buf->count == 1);

#if !defined(JAGE_RHI_TESTS_NO_NEW_HOOK)
        g_news = 0;
        g_count_news = true;
        const r::MemoryTotals zero_alloc_totals = dev->memory_totals();
        g_count_news = false;
        JAGE_CHECK(g_news == 0 && zero_alloc_totals.deferred_bytes == mid.deferred_bytes);
#endif
        dev->end_frame();
        JAGE_CHECK(core::latest_value("rhi.texture_bytes", true) == static_cast<std::int64_t>(mid.texture_bytes));
        JAGE_CHECK(core::latest_value("rhi.buffer_bytes", true) == static_cast<std::int64_t>(mid.buffer_bytes));
        JAGE_CHECK(core::latest_value("rhi.deferred_bytes", true) == static_cast<std::int64_t>(mid.deferred_bytes));

        // Next frame retires the deferred texture and buffer.
        dev->begin_frame();
        const r::MemoryTotals after = dev->memory_totals();
        JAGE_CHECK(after.deferred_bytes == 0 && after.texture_bytes == mid.texture_bytes && after.buffer_bytes == mid.buffer_bytes);
        check_matches_by_name(after);
        const std::vector<r::MemoryUse> after_rows = dev->memory_by_name();
        JAGE_CHECK(find_row(after_rows, "shared-name", r::MemoryUse::Kind::Texture, true) == nullptr);
        JAGE_CHECK(find_row(after_rows, "shared-name", r::MemoryUse::Kind::Buffer, true) == nullptr);
        dev->end_frame();
        JAGE_CHECK(core::latest_value("rhi.deferred_bytes", true) == 0);
    }

    core::set_profiler_always(prev_always);
    dev->destroy(b2);
    dev->destroy(t_cube);
    dev->destroy(t_unnamed);
    dev->destroy_swapchain(sc);
    dev->begin_frame();
    dev->end_frame();
    dev->begin_frame();
    dev->end_frame();
    const r::MemoryTotals clean = dev->memory_totals();
    JAGE_CHECK(clean.textures == base.textures && clean.texture_bytes == base.texture_bytes && clean.buffers == 0 && clean.buffer_bytes == 0 && clean.deferred_bytes == 0);
    check_matches_by_name(clean);
}

JAGE_TEST(null, rhi_info_json_honours_classes_and_memory_flags) {
    if (!p::has(p::Capability::ProcessLaunch)) return;
    namespace j = jage::core::json;

    const auto run_json = [](std::span<const std::string_view> args) {
        p::ProcessResult res;
        JAGE_CHECK(jage::test::run_process(JAGE_CLI_BINARY, args, res));
        j::Value doc;
        j::ParseError pe;
        JAGE_CHECK(j::parse(res.stdout_text, doc, pe) && doc.type() == j::Type::Object);
        return doc;
    };

    const std::string_view plain_args[] = {"rhi-info", "--backend", "null", "--json"};
    const j::Value plain = run_json(plain_args);
    JAGE_CHECK(plain.find("classes") == nullptr);
    JAGE_CHECK(plain.find("memory") == nullptr);
    JAGE_CHECK(plain.find("drawn_memory") != nullptr && plain.find("drawn_memory")->as_string() == "shared");

    const std::string_view cls_args[] = {"rhi-info", "--backend", "null", "--classes", "--json"};
    const j::Value with_cls = run_json(cls_args);
    const j::Value* cls = with_cls.find("classes");
    JAGE_CHECK(cls != nullptr && cls->type() == j::Type::Object);
    if (cls != nullptr && cls->type() == j::Type::Object) {
        const j::Value* avail = cls->find("available");
        const j::Value* entries = cls->find("classes");
        const j::Value* notes = cls->find("driver_notes");
        JAGE_CHECK(avail != nullptr && avail->type() == j::Type::Bool);
        JAGE_CHECK(entries != nullptr && entries->type() == j::Type::Array);
        JAGE_CHECK(notes != nullptr && notes->type() == j::Type::Array);
        if (avail != nullptr && avail->type() == j::Type::Bool) {
            if (avail->as_bool()) {
                JAGE_CHECK(entries != nullptr && !entries->as_array().empty());
                if (entries != nullptr && !entries->as_array().empty()) {
                    const j::Value& first = entries->as_array().front();
                    JAGE_CHECK(first.find("name") != nullptr && first.find("meets") != nullptr && first.find("requirements") != nullptr);
                }
            } else {
                const j::Value* note = cls->find("note");
                JAGE_CHECK(note != nullptr && note->type() == j::Type::String && note->as_string().find("null") != std::string::npos);
            }
        }
    }

    const std::string_view both_args[] = {"rhi-info", "--backend", "null", "--classes", "--memory", "--json"};
    const j::Value both = run_json(both_args);
    JAGE_CHECK(both.find("classes") != nullptr && both.find("classes")->type() == j::Type::Object);
    JAGE_CHECK(both.find("memory") != nullptr && both.find("memory")->type() == j::Type::Object);
}

JAGE_TEST(null, a_frame_records_its_rhi_zones_and_counters) {
    namespace core = jage::core;
    auto dev = null_device(true);
    JAGE_CHECK(dev != nullptr);
    if (!dev) return;

    r::SwapchainDesc sd;
    sd.width = 16;
    sd.height = 16;
    sd.format = r::Format::RGBA8Unorm;
    const r::SwapchainHandle sc = dev->create_swapchain(sd);

    r::TextureDesc td;
    td.width = 16;
    td.height = 16;
    td.format = r::Format::RGBA8Unorm;
    td.usage = r::TextureUsage::RenderTarget | r::TextureUsage::Sampled;
    td.name = "g5-rt";
    const r::TextureHandle rt = dev->create_texture(td);

    r::BufferDesc bd;
    bd.size = 512;
    bd.memory = r::MemoryKind::Upload;
    bd.name = "g5-buf";
    const r::BufferHandle buf = dev->create_buffer(bd);
    JAGE_CHECK(sc.valid() && rt.valid() && buf.valid());

    r::CommandList* cl = dev->create_command_list(r::QueueType::Graphics, "g5-list");
    const std::uint8_t dummy_code[4] = {1, 2, 3, 4};

    const bool prev_always = core::profiler_always();
    core::set_profiler_always(false);

    // Consumer attached: one frame captures all seven rhi zones and all FrameStats / memory counters.
    {
        core::ProfilerConsumer consumer;
        core::reset();

        dev->begin_frame();
        const r::TextureHandle sc_img = dev->acquire_image(sc);
        JAGE_CHECK(sc_img.valid());

        r::ShaderDesc vsd, fsd, csd;
        vsd.stage = r::ShaderStage::Vertex; vsd.code = dummy_code; vsd.code_hash = 0x3264'0001ull; vsd.name = "g5-vs";
        fsd.stage = r::ShaderStage::Fragment; fsd.code = dummy_code; fsd.code_hash = 0x3264'0002ull; fsd.name = "g5-fs";
        csd.stage = r::ShaderStage::Compute; csd.code = dummy_code; csd.code_hash = 0x3264'0003ull; csd.name = "g5-cs";
        auto vs = dev->create_shader(vsd);
        auto fs = dev->create_shader(fsd);
        auto cs = dev->create_shader(csd);
        r::GraphicsPipelineDesc gpd;
        gpd.vertex = vs.get();
        gpd.fragment = fs.get();
        gpd.color_count = 1;
        gpd.color_formats[0] = r::Format::RGBA8Unorm;
        gpd.name = "g5-gfx";
        const r::PipelineHandle gfx = dev->create_graphics_pipeline(gpd);
        r::ComputePipelineDesc cpd;
        cpd.compute = cs.get();
        cpd.name = "g5-comp";
        const r::PipelineHandle comp = dev->create_compute_pipeline(cpd);
        JAGE_CHECK(gfx.valid() && comp.valid());

        r::RenderPassDesc rp;
        rp.color_count = 1;
        rp.colors[0].texture = rt;
        rp.colors[0].load = r::LoadOp::Clear;
        rp.colors[0].store = r::StoreOp::Store;

        cl->begin();
        cl->begin_render_pass(rp);
        cl->set_pipeline(gfx);
        cl->draw(3, 1, 0, 0);
        cl->draw(3, 1, 0, 0);
        cl->end_render_pass();
        cl->begin_compute_pass(r::ComputePassDesc{});
        cl->set_pipeline(comp);
        cl->dispatch(1, 1, 1);
        cl->end_compute_pass();
        cl->end();

        const std::uint64_t fence = dev->submit(r::QueueType::Graphics, {&cl, 1});
        dev->wait(r::QueueType::Graphics, fence);
        dev->present(sc);
        dev->end_frame();

        const r::MemoryTotals totals = dev->memory_totals();
        const core::Capture cap = core::capture();
        const auto has_zone = [&](std::string_view name) {
            for (const core::Zone& z : cap.zones)
                if (z.subsystem == "rhi" && z.name == name) return true;
            return false;
        };
        const auto counter_value = [&](std::string_view name, std::int64_t& out) {
            for (const core::CounterSample& s : cap.counters) {
                if (s.subsystem == "rhi" && s.name == name) { out = s.value; return true; }
            }
            return false;
        };

        JAGE_CHECK(has_zone("begin_frame"));
        JAGE_CHECK(has_zone("acquire_image"));
        JAGE_CHECK(has_zone("submit"));
        JAGE_CHECK(has_zone("present"));
        JAGE_CHECK(has_zone("wait"));
        JAGE_CHECK(has_zone("create_shader"));
        JAGE_CHECK(has_zone("create_pipeline"));

        std::int64_t v = -1;
        JAGE_CHECK(counter_value("rhi.command_lists", v) && v == 1);
        JAGE_CHECK(counter_value("rhi.draws", v) && v == 2);
        JAGE_CHECK(counter_value("rhi.dispatches", v) && v == 1);
        JAGE_CHECK(counter_value("rhi.pipeline_misses", v) && v == 2);
        JAGE_CHECK(counter_value("rhi.texture_bytes", v) && v == static_cast<std::int64_t>(totals.texture_bytes) && v > 0);
        JAGE_CHECK(counter_value("rhi.buffer_bytes", v) && v == static_cast<std::int64_t>(totals.buffer_bytes) && v == 512);
        JAGE_CHECK(counter_value("rhi.deferred_bytes", v) && v == 0);

        dev->destroy(gfx);
        dev->destroy(comp);
    }

    // No-consumer check: with profiler_always(false) and no attached consumer, a frame allocates no thread ring and records nothing.
    core::reset();
    const std::size_t rings_before = core::profiler_ring_bytes();
    std::thread quiet([&] {
        dev->begin_frame();
        (void)dev->acquire_image(sc);
        r::ShaderDesc qsd;
        qsd.stage = r::ShaderStage::Compute; qsd.code = dummy_code; qsd.code_hash = 0x3264'0004ull; qsd.name = "g5-quiet-cs";
        auto qcs = dev->create_shader(qsd);
        r::ComputePipelineDesc qcpd;
        qcpd.compute = qcs.get();
        qcpd.name = "g5-quiet-comp";
        const r::PipelineHandle qcomp = dev->create_compute_pipeline(qcpd);
        cl->begin();
        cl->begin_compute_pass(r::ComputePassDesc{});
        cl->set_pipeline(qcomp);
        cl->dispatch(1, 1, 1);
        cl->end_compute_pass();
        cl->end();
        const std::uint64_t f = dev->submit(r::QueueType::Graphics, {&cl, 1});
        dev->wait(r::QueueType::Graphics, f);
        dev->present(sc);
        dev->end_frame();
        dev->destroy(qcomp);
    });
    quiet.join();
    JAGE_CHECK(core::profiler_ring_bytes() == rings_before);
    const core::Capture quiet_cap = core::capture();
    bool saw_rhi_zone = false, saw_rhi_counter = false;
    for (const core::Zone& z : quiet_cap.zones) if (z.subsystem == "rhi") saw_rhi_zone = true;
    for (const core::CounterSample& s : quiet_cap.counters) if (s.subsystem == "rhi") saw_rhi_counter = true;
    JAGE_CHECK(!saw_rhi_zone && !saw_rhi_counter);

    core::set_profiler_always(prev_always);
    dev->destroy_command_list(cl);
    dev->destroy(buf);
    dev->destroy(rt);
    dev->destroy_swapchain(sc);
}

// Bug: a frame's GPU time was the union of its own runs alone, so what two frames ran in at once counted in both and the frames added up to more than the time that passed.
JAGE_TEST(null, frames_that_run_at_once_on_the_gpu_add_up_to_no_more_than_the_time_that_passed) {
    constexpr std::int64_t kMs = 1'000'000;
    for (const std::int64_t cameras : {1, 2, 3}) {
        // frames without a pause: each camera's first buffer runs beside the frame before, the rest follows it
        r::FrameRuns runs;
        const std::int64_t period = 5 * cameras * kMs, early = 2 * cameras * kMs;
        std::uint64_t sum = 0, unions = 0, read = 0;
        for (std::uint64_t f = 1; f <= 240; ++f) {
            const std::int64_t at = static_cast<std::int64_t>(f) * period;
            std::vector<r::GpuRun> mine;
            for (std::int64_t c = 0; c < cameras; ++c) {
                mine.push_back({at - early + c * kMs / 4, at + c * 5 * kMs + kMs});
                mine.push_back({at + c * 5 * kMs + kMs / 2, at + (c + 1) * 5 * kMs});
            }
            for (std::size_t i = 0; i < mine.size(); ++i) runs.begin(f);
            for (std::size_t i = mine.size(); i-- > 0;) runs.end(f, mine[i]);  // the handlers come in any order
            r::merge_runs(mine);
            unions += r::runs_ns(mine);
            std::uint64_t ns = 0;
            if (runs.time(f, ns)) { sum += ns; ++read; }
        }
        const std::uint64_t passed = static_cast<std::uint64_t>(240 * period + early);
        std::printf("    %lld camera(s): %.0f ms passed, the frames' own times %.0f ms, their unions %.0f ms\n", static_cast<long long>(cameras), static_cast<double>(passed) / 1e6, static_cast<double>(sum) / 1e6, static_cast<double>(unions) / 1e6);
        JAGE_CHECK(read == 240 && sum == passed && unions > passed);
    }
    // a pause between a frame's buffers and between frames is nobody's time; a run that lasts into the next two frames is its own frame's
    r::FrameRuns runs;
    const auto frame = [&](std::uint64_t f, std::initializer_list<r::GpuRun> list) {
        for (std::size_t i = 0; i < list.size(); ++i) runs.begin(f);
        for (const r::GpuRun& run : list) runs.end(f, run);
        std::uint64_t ns = 0;
        return runs.time(f, ns) ? ns : 0;
    };
    JAGE_CHECK(frame(1, {{0, 10}, {20, 100}}) == 90 && frame(2, {{60, 120}}) == 20 && frame(3, {{110, 130}, {140, 150}}) == 20 && frame(4, {{125, 145}}) == 10);
    JAGE_CHECK(frame(5, {{130, 150}}) == 1);  // all of it beside earlier frames still is a reading
    std::vector<r::GpuRun> before;
    JAGE_CHECK(runs.earlier(4, before) && before.size() == 3 && before[0].begin == 0 && before[0].end == 10 && before[1].end == 130 && before[2].begin == 140);
    // no answer while an earlier frame runs; a frame nobody timed is passed over, one without runs and one overwritten have none
    std::uint64_t ns = 7;
    runs.begin(6);
    JAGE_CHECK(frame(7, {{200, 210}}) == 0 && !runs.time(6, ns) && ns == 0 && !runs.earlier(7, before));
    runs.end(6, {150, 205});
    JAGE_CHECK(runs.time(7, ns) && ns == 5 && runs.time(6, ns) && ns == 55);
    JAGE_CHECK(frame(9, {{300, 310}}) == 10 && !runs.time(8, ns) && frame(10, {{}}) == 0);
    JAGE_CHECK(frame(15, {{400, 410}}) == 10 && !runs.time(7, ns) && runs.time(9, ns));
}
