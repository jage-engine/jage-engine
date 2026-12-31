// renderer.test_scene_webgpu: the renderer test scene on the WebGPU device in a browser page, its reference twin, its frame time, its GPU cull counts and its depth of field at four samples (manual 15).
#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <memory>
#include <span>
#include <string>
#include <vector>

#include <emscripten/em_asm.h>
#include <emscripten/emscripten.h>
#include <emscripten/eventloop.h>

#include "jage/core/diagnostics.hpp"
#include "jage/ecs/ecs.hpp"
#include "jage/jobs/jobs.hpp"
#include "jage/platform/file.hpp"
#include "jage/platform/time.hpp"
#include "jage/renderer/components.hpp"
#include "jage/renderer/post.hpp"
#include "jage/renderer/renderer.hpp"
#include "jage/renderer/test_scene.hpp"
#include "jage/rhi/rhi.hpp"
#include "jage/renderer/texture_draw.hpp"
#include "jage/rhi/webgpu.hpp"
#include "jage/scene/components.hpp"
#include "jage/shaders/compiler.hpp"
#include "jage/test/reference.hpp"
#include "jage/test/test.hpp"

#include "../depth_reader.hpp"

namespace r = jage::rhi;
namespace p = jage::platform;

namespace {

constexpr int kTimedFrames = 30, kCullFrames = 8, kFirstFrames = 8;
// The last frames, each with a Gaussian depth of field but the third: one sample, four samples, four samples and no effect.
constexpr int kDepthFrames = 3, kFirstDepthFrame = kTimedFrames + kCullFrames + 1;
constexpr const char* kReference = "/jage/ref/test-scene.webgpu.rgba";
constexpr const char* kTreeReference = "engine/renderer/tests/ref/test-scene.webgpu.rgba";

// One frame's GPU span: the start of a pass submitted before the frame's and the end of one after its last (the read-back's copy).
struct GpuSpan {
    r::QueryPoolHandle before, after;
    r::CommandList* list = nullptr;
    r::TextureHandle texel;
};

struct Page {
    std::unique_ptr<r::Device> device;
    std::unique_ptr<rn::Renderer> renderer;
    std::unique_ptr<jage::ecs::World> world;
    jage::ecs::Entity camera;
    std::vector<std::uint8_t> depth_pictures[kDepthFrames];
    std::vector<float> depths[2];  // the resolved linear depth of the frames at one and at four samples
    DepthReader* reader = nullptr;
    r::ReadbackTicket depth_ticket;
    std::uint64_t channel_read = 0;
    bool linear_depth[kDepthFrames] = {};
    rn::Renderer::ImageRun run;
    GpuSpan span;
    int frame = 0, steps = 0, failures = 0, compared_frame = -1, span_steps = 0, spans_lost = 0;
    bool waiting = false, pending = false, spanning = false, print_frame = false;
    std::int64_t frame_start = 0, frames_ns = 0, record_ns = 0;
    std::vector<std::uint64_t> gpu_ns;  // each timed frame's span
};
Page g;

void finish(int code) {
    if (code != 0) {
        std::vector<std::uint8_t> missing;
        if (p::read_file(jage::shaders::missing_requests_file(), missing) && !missing.empty()) std::printf("jage-missing-begin\n%.*s\njage-missing-end\n", static_cast<int>(missing.size()), reinterpret_cast<const char*>(missing.data()));
    }
    if (g.span.list != nullptr) g.device->destroy_command_list(g.span.list);
    if (g.span.texel.valid()) g.device->destroy(g.span.texel);
    g.renderer.reset();
    g.world.reset();
    g.device.reset();
    std::printf("jage-exit %d\n", code);
    std::fflush(stdout);
    emscripten_force_exit(code);
}

void print_frame(const std::vector<std::uint8_t>& out) {
    std::printf("jage-frame-begin %zu\n", out.size());
    static const char* kHex = "0123456789abcdef";
    std::string line;
    for (std::size_t i = 0; i < out.size(); ++i) {
        line += kHex[out[i] >> 4];
        line += kHex[out[i] & 15];
        if (line.size() >= 2048 || i + 1 == out.size()) { std::printf("%s\n", line.c_str()); line.clear(); }
    }
    std::printf("jage-frame-end\n");
}

// The first frame drawn with the ambient probe in against the twin: a pixel more than 8 levels off in a colour channel counts, over 1 % fails.
void compare(const std::vector<std::uint8_t>& out) {
    const std::span<const float, 28> sh = g.renderer->ambient_probe();
    std::printf("    test scene: frame %d is the first with the ambient probe in, its constant terms %.4f %.4f %.4f\n", g.frame, static_cast<double>(sh[3]), static_cast<double>(sh[7]), static_cast<double>(sh[11]));
    std::vector<std::uint8_t> ref;
    if (!jage::test::load_reference(kReference, out, ref, false)) {
        std::printf("    test scene: no reference %s; web_run.mjs --write-frame %s writes this run's frame (manual 15, \"The test scene on WebGPU\")\n", kTreeReference, kTreeReference);
        ++g.failures;
    } else if (ref.size() != out.size()) {
        std::printf("    test scene: %s holds %zu bytes, the frame %zu\n", kTreeReference, ref.size(), out.size());
        ++g.failures;
    } else {
        std::size_t far = 0;
        for (std::size_t i = 0; i + 4 <= out.size(); i += 4) {
            bool off = false;
            for (std::size_t k = 0; k < 3; ++k) off = off || (out[i + k] > ref[i + k] ? out[i + k] - ref[i + k] : ref[i + k] - out[i + k]) > 8;
            if (off) ++far;
        }
        const std::size_t pixels = out.size() / 4;
        std::printf("    test scene: frame %d, %zu of %zu pixels more than 8 levels off %s\n", g.frame, far, pixels, kTreeReference);
        if (far * 100 > pixels) ++g.failures;
    }
    if (g.failures != 0 || g.print_frame) print_frame(out);
}

// A pass that clears a texel: an Apple GPU samples timestamps at the boundaries of work, and an empty compute pass gave zeros.
void span_pass(r::QueryPoolHandle pool, bool begin) {
    r::RenderPassDesc rp;
    rp.name = "frame-span";
    rp.color_count = 1;
    rp.colors[0].texture = g.span.texel;
    rp.timestamps = pool;
    (begin ? rp.timestamp_begin : rp.timestamp_end) = 0;
    g.span.list->begin();
    g.span.list->begin_render_pass(rp);
    g.span.list->end_render_pass();
    g.span.list->end();
    r::CommandList* lists[] = {g.span.list};
    (void)g.device->submit(r::QueueType::Graphics, lists);
}

void begin_span() {
    if (!g.device->capabilities().timestamps) return;
    if (g.span.list == nullptr) {
        g.span.list = g.device->create_command_list(r::QueueType::Graphics, "frame-span");
        r::TextureDesc td;
        td.width = td.height = 1;
        td.format = r::Format::RGBA8Unorm;
        td.usage = r::TextureUsage::RenderTarget;
        td.name = "frame-span";
        g.span.texel = g.device->create_texture(td);
    }
    g.span.before = g.device->create_query_pool(1);
    g.span.after = g.device->create_query_pool(1);
    span_pass(g.span.before, true);
}

void end_span() {
    if (!g.span.before.valid()) return;
    span_pass(g.span.after, false);
    g.spanning = true;
}

// True once the span's two timestamps are in, the device has none, or they did not come within 2000 polls.
bool settle_span() {
    if (!g.spanning) return true;
    std::uint64_t a = 0, b = 0;
    const bool in = g.device->resolve_timestamps(g.span.before, std::span<std::uint64_t>(&a, 1)) && g.device->resolve_timestamps(g.span.after, std::span<std::uint64_t>(&b, 1));
    if (!in && ++g.span_steps < 2000) return false;
    if (!in) ++g.spans_lost;
    else if (g.frame > 1 && g.frame <= kTimedFrames + 1 && b >= a) g.gpu_ns.push_back(b - a);  // the span of frame g.frame - 1
    g.span_steps = 0;
    g.device->destroy(g.span.before);
    g.device->destroy(g.span.after);
    g.span.before = g.span.after = {};
    g.spanning = false;
    return true;
}

void report_cull() {
    const rn::RenderStats& rs = g.renderer->stats();
    std::printf("test_scene_webgpu: after %d frames on the GPU cull stage: gpu_cull %d, visible %u, drawn %u, triangles %llu, shadow casters %u\n", kCullFrames, rs.gpu_cull ? 1 : 0, rs.visible, rs.drawn_instances,
                static_cast<unsigned long long>(rs.triangles), rs.shadow_casters);
    if (!rs.gpu_cull || rs.visible == 0 || rs.triangles == 0) { std::printf("    the GPU cull stage's counts did not come back\n"); ++g.failures; }
}

void add_depth_of_field() {
    rn::link_post_components();
    rn::VolumeProfile profile;
    profile.settings.depth_of_field.mode = {rn::DepthOfFieldMode::Gaussian, true};
    profile.settings.depth_of_field.gaussian_start = {8.0f, true};
    profile.settings.depth_of_field.gaussian_end = {20.0f, true};
    constexpr std::uint64_t kProfile = 9605;
    g.renderer->volumes().bind_profile(kProfile, profile);
    const jage::ecs::TypeId types[] = {jage::ecs::type_id<jage::scene::Transform>(), jage::ecs::type_id<rn::Volume>()};
    rn::Volume* volume = g.world->get<rn::Volume>(g.world->create(types));
    volume->global = true;
    volume->weight = 1;
    volume->profile.id = kProfile;
    g.world->get<rn::Camera>(g.camera)->post_processing = true;
    auto reader = std::make_unique<DepthReader>(*g.device);
    g.reader = reader.get();
    g.renderer->add_feature(std::move(reader));
    g.world->advance_tick();
}

// Pixels of the rows [from, to) more than 8 levels apart in a colour channel.
std::size_t pixels_apart(const std::vector<std::uint8_t>& a, const std::vector<std::uint8_t>& b, std::size_t from, std::size_t to) {
    std::size_t n = 0;
    for (std::size_t i = from * 320 * 4; i + 4 <= to * 320 * 4 && i + 4 <= a.size() && i + 4 <= b.size(); i += 4) {
        bool off = false;
        for (std::size_t k = 0; k < 3; ++k) off = off || (a[i + k] > b[i + k] ? a[i + k] - b[i + k] : b[i + k] - a[i + k]) > 8;
        if (off) ++n;
    }
    return n;
}

// The four-sample frame's resolved depth is the one-sample frame's wherever the surface is smooth, its neighbours within 2 % of it.
void compare_depths() {
    constexpr std::size_t kW = 320, kH = 180;
    const auto& [one, four] = g.depths;
    if (one.size() != kW * kH || four.size() != one.size()) { std::printf("    linear depth: a read-back is missing\n"); ++g.failures; return; }
    std::size_t smooth = 0, surface = 0, off = 0;
    float worst = 0;
    for (std::size_t y = 1; y + 1 < kH; ++y) for (std::size_t x = 1; x + 1 < kW; ++x) {
        const float at = one[y * kW + x];
        float lo = at, hi = at;
        for (std::size_t v = y - 1; v <= y + 1; ++v) for (std::size_t u = x - 1; u <= x + 1; ++u) { lo = std::min(lo, one[v * kW + u]); hi = std::max(hi, one[v * kW + u]); }
        if (!(at > 0) || hi - lo > at * 0.02f) continue;
        ++smooth;
        if (at < 900) ++surface;  // the far plane, 1000, is the background
        const float apart = std::abs(four[y * kW + x] - at) / at;
        worst = std::max(worst, apart);
        if (!(apart <= 0.02f)) ++off;
    }
    std::printf("test_scene_webgpu: linear depth at four samples against one: %zu smooth pixels, %zu of them on surfaces, %zu more than 2 %% off, the worst %.3f %%\n", smooth, surface, off, static_cast<double>(worst) * 100);
    if (surface < 5000 || off * 1000 > smooth) ++g.failures;
}

// Bug: WebGPU refused the hardware resolve of the four-sample R32Float linear depth, so a frame with a reader of it drew nothing.
void compare_depth_frames() {
    compare_depths();
    const auto& [one, four, sharp] = g.depth_pictures;
    const std::size_t pixels = 320 * 180;
    if (one.size() != pixels * 4 || four.size() != one.size() || sharp.size() != one.size()) { std::printf("    depth of field: a picture is missing\n"); ++g.failures; return; }
    // the lowest quarter lies within 5 m of the camera, in front of the blur's start
    const std::size_t samples = pixels_apart(one, four, 0, 180), blurred = pixels_apart(four, sharp, 0, 135), near_blurred = pixels_apart(four, sharp, 135, 180);
    std::printf("test_scene_webgpu: depth of field at four samples: %zu of %zu pixels more than 8 levels off one sample, %zu blurred beyond the near rows, %zu in them\n", samples, pixels, blurred, near_blurred);
    if (!g.linear_depth[0] || !g.linear_depth[1] || g.linear_depth[2]) { std::printf("    depth of field: the linear depth was drawn %d %d %d, 1 1 0 expected\n", g.linear_depth[0], g.linear_depth[1], g.linear_depth[2]); ++g.failures; }
    if (samples * 20 > pixels || blurred < 200 || near_blurred * 100 > pixels / 4) ++g.failures;
}

void report() {
    const r::webgpu::Stats st = r::webgpu::stats(*g.device);
    std::printf("test_scene_webgpu: %d frames at 320x180, %.2f ms a frame with its read-back, %.2f ms of it recording and submitting", kTimedFrames, static_cast<double>(g.frames_ns) / 1e6 / kTimedFrames,
                static_cast<double>(g.record_ns) / 1e6 / kTimedFrames);
    // the median: the browser's GPU clock jumps by seconds now and then between two timestamps of one frame
    if (!g.gpu_ns.empty()) {
        std::sort(g.gpu_ns.begin(), g.gpu_ns.end());
        std::printf(", %.2f ms on the GPU (the median of %zu frames' timestamps)", static_cast<double>(g.gpu_ns[g.gpu_ns.size() / 2]) / 1e6, g.gpu_ns.size());
    }
    else std::printf(", no GPU time (the adapter has no timestamp-query)");
    if (g.spans_lost != 0) std::printf(", %d frames' timestamps did not come back", g.spans_lost);
    std::printf("; %llu pipelines, %llu validation errors\n", static_cast<unsigned long long>(st.pipelines), static_cast<unsigned long long>(st.uncaptured_errors));
    compare_depth_frames();
    if (g.spans_lost != 0) ++g.failures;
    if (g.compared_frame < 0) { std::printf("    no frame within the first %d had the ambient probe in\n", kFirstFrames); ++g.failures; }
    finish(g.failures == 0 && st.uncaptured_errors == 0 ? 0 : 1);
}

rn::RenderSettings frame_settings() {
    rn::RenderSettings s = rn::test_scene_settings();
    if (g.frame > kTimedFrames && g.frame < kFirstDepthFrame) s.cull_stage = rn::CullStage::Gpu;
    if (g.frame >= kFirstDepthFrame) {
        s.msaa = g.frame == kFirstDepthFrame ? 1 : 4;
        s.post_effects = g.reader->active = g.frame < kFirstDepthFrame + 2;
    }
    return s;
}

bool draw_channels() {
    auto& renderer = *g.renderer;
    const auto target = renderer.create_texture("channel-result", 2, 1, rn::TextureFormat::RGBA8, true, false);
    std::vector<rn::TextureDrawOp> stamps;
    for (const auto format : {rn::TextureFormat::R8, rn::TextureFormat::RG8}) {
        const auto id = renderer.create_texture("channels", 1, 1, format, true, false);
        auto* cpu = renderer.runtime_texture(id);
        if (!cpu || g.device->texture_desc(renderer.texture_handle(id)).format != rn::texture_layout(format).storage) return false;
        cpu->set_pixel(0, 0, {0.2f, 0.6f, 0.8f, 0});
        if (!renderer.apply_texture(id)) return false;
        stamps.push_back(rn::TextureDrawOp::make_stamp(id, {format == rn::TextureFormat::R8 ? 0.5f : 1.5f, 0.5f}, {1, 1}));
    }
    if (!renderer.draw_texture(target, stamps)) return false;
    g.channel_read = renderer.request_texture_readback(target);
    return g.channel_read != 0;
}

void step(void*) {
    if (++g.steps > 200000) { std::printf("test_scene_webgpu: no answer from the browser\n"); finish(1); return; }
    if (g.device == nullptr) {
        const r::webgpu::Start s = r::webgpu::device_state();
        if (s == r::webgpu::Start::Failed) { std::printf("test_scene_webgpu: %s\n", r::webgpu::device_failure().c_str()); finish(1); return; }
        if (s != r::webgpu::Start::Ready) { emscripten_set_timeout(step, 1, nullptr); return; }
        r::DeviceDesc dd;
        dd.backend = r::Backend::WebGpu;
        dd.prefer_native = false;
        g.device = r::create_device(dd);
        if (g.device == nullptr) { finish(1); return; }
        std::printf("test_scene_webgpu: %s\n", g.device->capabilities().device_name.c_str());
        rn::link_renderer_components();
        jage::scene::link_builtin_components();
        g.renderer = std::make_unique<rn::Renderer>(*g.device);
        std::string error;
        const std::int64_t t0 = p::monotonic_ns();
        if (!g.renderer->init(error)) { std::printf("test_scene_webgpu: init: %s\n", error.c_str()); finish(1); return; }
        std::printf("test_scene_webgpu: renderer init %.1f ms\n", static_cast<double>(p::monotonic_ns() - t0) / 1e6);
        g.world = std::make_unique<jage::ecs::World>();
        rn::TestScene ts;
        if (!rn::build_test_scene(*g.renderer, *g.world, ts, error)) { std::printf("test_scene_webgpu: scene: %s\n", error.c_str()); finish(1); return; }
        g.camera = ts.camera;
        emscripten_set_timeout(step, 1, nullptr);
        return;
    }
    g.device->poll_completions();
    if (g.waiting) {
        if (!g.device->readback_ready(g.run.ticket) || (g.depth_ticket.valid() && !g.device->readback_ready(g.depth_ticket))) { emscripten_set_timeout(step, 1, nullptr); return; }
        std::vector<std::uint8_t> out;
        std::string error;
        if (!g.renderer->finish_render_to_image(g.run, out, error)) { std::printf("test_scene_webgpu: %s\n", error.c_str()); finish(1); return; }
        if (g.frame > 0 && g.frame <= kTimedFrames) g.frames_ns += p::monotonic_ns() - g.frame_start;
        if (g.compared_frame < 0 && !g.pending && g.frame < kFirstFrames) { g.compared_frame = g.frame; compare(out); }
        if (g.frame >= kFirstDepthFrame) g.depth_pictures[g.frame - kFirstDepthFrame] = std::move(out);
        if (g.depth_ticket.valid()) g.depths[g.frame - kFirstDepthFrame] = g.reader->depth();
        g.depth_ticket = {};
        g.waiting = false;
        ++g.frame;
        if (g.frame == kFirstDepthFrame) { report_cull(); add_depth_of_field(); }
    }
    if (!settle_span()) { emscripten_set_timeout(step, 1, nullptr); return; }
    if (g.frame >= kFirstDepthFrame + kDepthFrames) {
        if (g.channel_read == 0 && !draw_channels()) { finish(1); return; }
        g.renderer->pump_texture_readbacks();
        std::uint32_t width = 0, height = 0;
        std::vector<std::uint8_t> pixels;
        const auto status = g.renderer->poll_texture_readback(g.channel_read, width, height, pixels);
        if (status == 0) { emscripten_set_timeout(step, 1, nullptr); return; }
        if (status < 0 || width != 2 || height != 1 || pixels != std::vector<std::uint8_t>{51, 0, 0, 255, 51, 153, 0, 255}) {
            std::printf("test_scene_webgpu: R8 and RG8 sample mismatch\n");
            ++g.failures;
        }
        report();
        return;
    }
    std::string error;
    g.frame_start = p::monotonic_ns();
    begin_span();
    if (!g.renderer->start_render_to_image(*g.world, frame_settings(), g.run, error)) { std::printf("test_scene_webgpu: frame %d: %s\n", g.frame, error.c_str()); finish(1); return; }
    if (g.frame > 0 && g.frame <= kTimedFrames) g.record_ns += p::monotonic_ns() - g.frame_start;
    end_span();
    g.pending = g.renderer->stats().ambient_probe_pending;
    if (g.frame >= kFirstDepthFrame) {
        g.linear_depth[g.frame - kFirstDepthFrame] = g.renderer->stats().motion_depth;
        if (g.reader->active && g.reader->buffer().valid()) g.depth_ticket = g.device->request_readback(g.reader->buffer());
    }
    g.waiting = true;
    emscripten_set_timeout(step, 1, nullptr);
}

}  // namespace

int main() {
    jage::test::install_sink();
    jage::shaders::set_cache_directory("/jage/cache");
    jage::shaders::set_engine_library_path("/jage/library");
    if (!jage::jobs::started()) jage::jobs::start();
    // page.html?...&trace=1: the pass trace, for a device loss
    if (MAIN_THREAD_EM_ASM_INT({ return new URLSearchParams(location.search).get('trace') === '1' ? 1 : 0; }) != 0) r::webgpu::set_pass_trace(true);
    // &frame=1: the compared frame between jage-frame-begin and jage-frame-end, for web_run.mjs --write-frame
    g.print_frame = MAIN_THREAD_EM_ASM_INT({ return new URLSearchParams(location.search).get('frame') === '1' ? 1 : 0; }) != 0;
    r::webgpu::request_device();
    emscripten_set_timeout(step, 1, nullptr);
    emscripten_exit_with_live_runtime();
    return 0;
}
