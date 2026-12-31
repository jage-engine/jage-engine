// source: own, manual 15 "Bench scenes"
#include "jage/renderer/bench.hpp"

#include <algorithm>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "quality_matrix.hpp"
#include "jage/core/json.hpp"
#include "jage/core/profiler.hpp"
#include "jage/jobs/jobs.hpp"
#include "jage/platform/time.hpp"
#include "jage/renderer/quality.hpp"
#include "jage/renderer/renderer_settings.hpp"
#include "jage/rendergraph/graph.hpp"

namespace jage::renderer {
namespace {
namespace r = rhi;
namespace rg = rendergraph;
using core::BenchOutcome;
using core::BenchParameter;
using core::BenchSession;
using core::json::Value;

}  // namespace

std::uint64_t memory_total(const std::vector<rhi::MemoryUse>& uses) {
    std::uint64_t t = 0;
    for (const rhi::MemoryUse& u : uses) t += u.bytes;
    return t;
}

bool apply_upscaler_bench_params(const core::BenchSession& session, RenderSettings& settings, std::string& error) {
    const std::string_view name = session.text("upscaler"), mode_name = session.text("upscaler_mode");
    const std::optional<UpscalerMode> mode = parse_upscaler_mode(mode_name.empty() ? std::string_view("quality") : mode_name);
    if (!mode) { error = "upscaler_mode is native_aa, quality, balanced, performance or ultra_performance"; return false; }
    if (name.empty() || name == "none") return true;
    if (name == "bicubic-fsr" || name == "bicubic-xess") {
        settings.upscaler = UpscalerBackend::None;
        settings.render_scale = upscaler_scale(name == "bicubic-fsr" ? UpscalerBackend::Fsr : UpscalerBackend::Xess, *mode);
        settings.render_scale_filter = RenderScaleFilter::Bicubic;
        return true;
    }
    const std::optional<UpscalerBackend> backend = parse_upscaler(name);
    if (!backend) { error = "upscaler is none, fsr, xess, bicubic-fsr or bicubic-xess"; return false; }
    settings.upscaler = *backend;
    settings.upscaler_mode = *mode;
    return true;
}

std::unique_ptr<rhi::Device> create_bench_device(core::BenchSession& session, core::BenchOutcome& outcome, std::string& error) {
    r::DeviceDesc dd;
    dd.name = "bench";
    std::unique_ptr<r::Device> dev = r::create_device(dd);
    if (!dev || dev->capabilities().backend == r::Backend::Null) {
        outcome = BenchOutcome::Unsupported;
        error = "no native GPU backend";
        return nullptr;
    }
    const r::Capabilities& caps = dev->capabilities();
    session.backend(r::backend_name(caps.backend), caps.device_name, caps.timestamps, BenchSession::Surface::Offscreen);
    outcome = BenchOutcome::Ran;
    return dev;
}

core::BenchOutcome run_bench_frames(core::BenchSession& session, rhi::Device& device, Renderer& renderer, ecs::World& world,
                                    RenderSettings& settings, const BenchFrameHooks& hooks, std::string& error) {
    session.fixed_hz(60);
    settings.environment_amortised = true;
    r::TextureDesc td;
    td.width = settings.width;
    td.height = settings.height;
    td.format = r::Format::RGBA16Float;
    td.usage = r::TextureUsage::CopyDest | r::TextureUsage::CopySource;
    td.name = "bench-target";
    const r::TextureHandle target = device.create_texture(td);
    rg::Graph graph(device);
    graph.set_gpu_timing(rg::GpuTiming::On);

    const auto render_one = [&]() -> bool {
        const core::ScopedZone frame_zone("frame", "renderer");
        {
            const core::ScopedZone device_begin("device-begin-frame", "renderer");
            device.begin_frame();
        }
        graph.begin();
        const rg::TextureId id = graph.import_texture(target, r::ResourceState::Common, "bench-target");
        renderer.render(world, graph, id, settings);
        graph.export_resource(id, r::ResourceState::Common);
        if (!graph.compile()) { error = "render graph did not compile"; device.end_frame(); return false; }
        graph.execute();
        const core::ScopedZone device_end("device-end-frame", "renderer");
        device.end_frame();
        return true;
    };

    const auto cleanup = [&]() {
        device.wait_idle();
        graph.release();
        device.destroy(target);
    };

    // load time ends with the first finished frame on the device
    if (!render_one()) { cleanup(); return BenchOutcome::Failed; }
    device.wait_idle();
    if (const std::string gpu = r::gpu_error_text(device); !gpu.empty()) { error = gpu; cleanup(); return BenchOutcome::Failed; }
    const std::uint64_t first_frame = graph.frame_data().frame + 1;
    std::uint64_t last_reported = ~std::uint64_t{0};
    const auto report_gpu = [&]() {
        const rg::FrameData& d = graph.frame_data();
        if (d.timed.empty() || d.timed_frame < first_frame || d.timed_frame == last_reported) return;
        last_reported = d.timed_frame;
        const std::uint64_t step_index = d.timed_frame - first_frame;
        for (const rg::PassTime& p : d.timed) session.gpu_pass(step_index, p.name, p.gpu_ns);
    };

    session.loaded();
    const double base_time = settings.time_seconds;
    bool ok = true;
    while (session.begin_step()) {
        const std::uint64_t step = session.step();
        settings.time_seconds = base_time + static_cast<double>(step) / 60.0;
        if (hooks.before_step != nullptr) hooks.before_step(hooks.user, step);
        const bool compiled = render_one();
        if (hooks.render_end_ns) *hooks.render_end_ns = platform::monotonic_ns();
        session.end_step();
        if (!compiled) { ok = false; break; }
        report_gpu();
        const RenderStats& st = renderer.stats();
        session.counter("draws", static_cast<std::int64_t>(st.draws));
        session.counter("visible", static_cast<std::int64_t>(st.visible));
        session.counter("extracted_instances", static_cast<std::int64_t>(st.instances));
        session.counter("triangles", static_cast<std::int64_t>(st.triangles));
        session.counter("camera_triangles_asked", static_cast<std::int64_t>(st.camera_triangles_asked));
        session.counter("camera_triangles_drawn", static_cast<std::int64_t>(st.camera_triangles_drawn));
        session.counter("shadow_triangles_asked", static_cast<std::int64_t>(st.shadow_triangles_asked));
        session.counter("shadow_triangles_drawn", static_cast<std::int64_t>(st.shadow_triangles_drawn));
        session.counter("triangle_excess", static_cast<std::int64_t>(st.triangle_excess));
        session.counter("triangle_error_1024", static_cast<std::int64_t>(st.triangle_error * 1024));
        session.counter("shadow_draws", static_cast<std::int64_t>(st.shadow_draws));
        session.counter("shadow_casters", static_cast<std::int64_t>(st.shadow_casters));
        session.counter("texture_binds", static_cast<std::int64_t>(st.texture_binds));
        session.counter("table_writes", static_cast<std::int64_t>(st.table_writes));
        if (hooks.after_step != nullptr) hooks.after_step(hooks.user, step);
    }

    // drain frames in flight so the last measured steps resolve their GPU timestamps
    const std::uint32_t drain = std::max(1u, device.frames_in_flight());
    for (std::uint32_t d = 0; d < drain && ok; ++d) {
        if (!render_one()) { ok = false; break; }
        report_gpu();
    }
    device.wait_idle();
    if (ok) {
        if (const std::string gpu = r::gpu_error_text(device); !gpu.empty()) { error = gpu; ok = false; }
    }
    if (ok) {
        const std::vector<r::MemoryUse> uses = r::merge_kinds(device.memory_by_name());
        if (!uses.empty()) {
            session.memory(memory_total(uses));
            const std::size_t top = std::min<std::size_t>(uses.size(), 10);
            for (std::size_t i = 0; i < top; ++i) {
                const std::string base_name = uses[i].name.empty() ? std::string("(unnamed)") : uses[i].name;
                session.memory_part(uses[i].deferred ? base_name + " (deferred)" : base_name, uses[i].bytes);
            }
        }
    }
    graph.release();
    device.destroy(target);
    return ok ? BenchOutcome::Ran : BenchOutcome::Failed;
}

}  // namespace jage::renderer
