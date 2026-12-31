// Probe rhi/driver-floor: measures process footprint minus engine-owned memory across render-only and mixed encoder phases (manual 08).
#include <cstdio>
#include <cstdint>
#include <memory>
#include <string>

#include "jage/core/diagnostics.hpp"
#include "jage/core/memory.hpp"
#include "jage/core/probes.hpp"
#include "jage/platform/time.hpp"
#include "jage/rhi/rhi.hpp"

namespace jage::rhi {
namespace {

constexpr int kPhaseFrames = 90;
constexpr std::int64_t kFrameNs = 1'000'000'000LL / 60;

double to_mib(std::uint64_t bytes) noexcept { return static_cast<double>(bytes) / 1048576.0; }

bool probe_driver_floor() {
    DeviceDesc dd;
    dd.name = "rhi-driver-floor";
    std::unique_ptr<Device> dev = create_device(dd);
    if (dev == nullptr || dev->capabilities().backend == Backend::Null) {
        core::set_probe_metric("backend", "null");
        return true;
    }

    TextureDesc td;
    td.width = 64;
    td.height = 64;
    td.format = Format::RGBA8Unorm;
    td.usage = TextureUsage::RenderTarget;
    td.name = "driver-floor-target";
    const TextureHandle target = dev->create_texture(td);

    BufferDesc src_desc;
    src_desc.size = 256;
    src_desc.memory = MemoryKind::Upload;
    src_desc.usage = BufferUsage::CopySource;
    src_desc.name = "driver-floor-src";
    const BufferHandle src = dev->create_buffer(src_desc);

    BufferDesc dst_desc;
    dst_desc.size = 256;
    dst_desc.memory = MemoryKind::Device;
    dst_desc.usage = BufferUsage::CopyDest;
    dst_desc.name = "driver-floor-dst";
    const BufferHandle dst = dev->create_buffer(dst_desc);

    CommandList* cl = dev->create_command_list(QueueType::Graphics, "driver-floor");
    if (!target.valid() || !src.valid() || !dst.valid() || cl == nullptr) {
        if (cl != nullptr) dev->destroy_command_list(cl);
        if (dst.valid()) dev->destroy(dst);
        if (src.valid()) dev->destroy(src);
        if (target.valid()) dev->destroy(target);
        return false;
    }

    bool transitioned = false;
    auto run_phase = [&](bool add_blit_and_compute, FrameStats& last_stats, core::MemoryReport& out_report) {
        std::int64_t next_frame = platform::monotonic_ns();
        for (int i = 0; i < kPhaseFrames; ++i) {
            const std::int64_t now = platform::monotonic_ns();
            if (now < next_frame) platform::sleep_ns(next_frame - now);
            next_frame += kFrameNs;

            dev->begin_frame();
            cl->begin();
            if (!transitioned) {
                const TextureBarrier tb[] = {{target, ResourceState::Common, ResourceState::RenderTarget}};
                cl->barrier(tb, {});
                transitioned = true;
            }
            RenderPassDesc rp;
            rp.name = "driver-floor-render";
            rp.color_count = 1;
            rp.colors[0].texture = target;
            rp.colors[0].load = LoadOp::Clear;
            rp.colors[0].store = StoreOp::Store;
            rp.colors[0].clear[3] = 1.0f;
            cl->begin_render_pass(rp);
            cl->end_render_pass();
            if (add_blit_and_compute) {
                cl->copy_buffer(src, 0, dst, 0, 256);
                ComputePassDesc cp;
                cp.name = "driver-floor-compute";
                cl->begin_compute_pass(cp);
                cl->end_compute_pass();
            }
            cl->end();
            CommandList* lists[] = {cl};
            (void)dev->submit(QueueType::Graphics, lists);
            last_stats = dev->frame_stats();
            dev->end_frame();
        }
        dev->wait_idle();
        out_report = core::memory_report();
    };

    FrameStats phase1_stats{};
    core::MemoryReport phase1_report;
    run_phase(false, phase1_stats, phase1_report);

    FrameStats phase2_stats{};
    core::MemoryReport phase2_report;
    run_phase(true, phase2_stats, phase2_report);

    const core::DriverFloor floor1 = core::compute_driver_floor(phase1_report);
    const core::DriverFloor floor2 = core::compute_driver_floor(phase2_report);
    const Capabilities& caps = dev->capabilities();
    core::set_probe_metric("backend", backend_name(caps.backend));
    core::set_probe_metric("device_software", static_cast<std::uint64_t>(caps.software ? 1 : 0));
    core::set_probe_metric("device_unified_memory", static_cast<std::uint64_t>(caps.unified_memory ? 1 : 0));
    core::set_probe_metric("device_memory_model", core::device_memory_model_name(phase1_report.device_memory_model));
    core::set_probe_metric("heap_source", phase1_report.heap_source);
    core::set_probe_metric("device_source", phase1_report.device_source);
    core::set_probe_metric("phase1_floor_measured", static_cast<std::uint64_t>(floor1.measured ? 1 : 0));
    core::set_probe_metric("phase1_floor_reason", floor1.reason);
    core::set_probe_metric("phase1_floor_bytes", floor1.bytes);
    core::set_probe_metric("phase1_footprint_bytes", phase1_report.footprint);
    core::set_probe_metric("phase1_heap_bytes", phase1_report.heap_in_use);
    core::set_probe_metric("phase1_committed_bytes", phase1_report.committed);
    core::set_probe_metric("phase1_device_bytes", phase1_report.device_allocated);
    core::set_probe_metric("phase1_engine_owned_bytes", phase1_report.engine_owned());
    core::set_probe_metric("phase1_render_encoders", phase1_stats.render_encoders);
    core::set_probe_metric("phase1_blit_encoders", phase1_stats.blit_encoders);
    core::set_probe_metric("phase1_compute_encoders", phase1_stats.compute_encoders);
    core::set_probe_metric("phase2_floor_measured", static_cast<std::uint64_t>(floor2.measured ? 1 : 0));
    core::set_probe_metric("phase2_floor_reason", floor2.reason);
    core::set_probe_metric("phase2_floor_bytes", floor2.bytes);
    core::set_probe_metric("phase2_footprint_bytes", phase2_report.footprint);
    core::set_probe_metric("phase2_heap_bytes", phase2_report.heap_in_use);
    core::set_probe_metric("phase2_committed_bytes", phase2_report.committed);
    core::set_probe_metric("phase2_device_bytes", phase2_report.device_allocated);
    core::set_probe_metric("phase2_engine_owned_bytes", phase2_report.engine_owned());
    core::set_probe_metric("phase2_render_encoders", phase2_stats.render_encoders);
    core::set_probe_metric("phase2_blit_encoders", phase2_stats.blit_encoders);
    core::set_probe_metric("phase2_compute_encoders", phase2_stats.compute_encoders);
    const auto format_floor = [](const core::DriverFloor& f, char (&buf)[96]) {
        if (f.measured) std::snprintf(buf, sizeof buf, "%.2f MiB", to_mib(f.bytes));
        else std::snprintf(buf, sizeof buf, "not measured (%.*s)", static_cast<int>(f.reason.size()), f.reason.data());
    };
    char floor1_text[96], floor2_text[96];
    format_floor(floor1, floor1_text);
    format_floor(floor2, floor2_text);
    char msg[640];
    std::snprintf(msg, sizeof msg,
                  "driver-floor (%s): phase1 floor %s (footprint %.2f, heap %.2f [%s], committed %.2f, device %.2f [%s], encoders r=%u b=%u c=%u); "
                  "phase2 floor %s (footprint %.2f, heap %.2f, committed %.2f, device %.2f, encoders r=%u b=%u c=%u)",
                  std::string(backend_name(caps.backend)).c_str(), floor1_text, to_mib(phase1_report.footprint), to_mib(phase1_report.heap_in_use),
                  phase1_report.heap_source.c_str(), to_mib(phase1_report.committed), to_mib(phase1_report.device_allocated), phase1_report.device_source.c_str(),
                  phase1_stats.render_encoders, phase1_stats.blit_encoders, phase1_stats.compute_encoders, floor2_text, to_mib(phase2_report.footprint),
                  to_mib(phase2_report.heap_in_use), to_mib(phase2_report.committed), to_mib(phase2_report.device_allocated), phase2_stats.render_encoders,
                  phase2_stats.blit_encoders, phase2_stats.compute_encoders);
    core::emit(core::Severity::Info, "rhi", msg);

    dev->wait_idle();
    dev->destroy_command_list(cl);
    dev->destroy(dst);
    dev->destroy(src);
    dev->destroy(target);

    const bool counters1 = phase1_report.footprint > 0 && phase1_report.heap_in_use > 0 && phase1_report.heap_source != "unknown" &&
                           phase1_report.device_allocated > 0 && phase1_report.device_source != "none";
    const bool counters2 = phase2_report.footprint > 0 && phase2_report.heap_in_use > 0 && phase2_report.heap_source != "unknown" &&
                           phase2_report.device_allocated > 0 && phase2_report.device_source != "none";
    const bool encoders1 = phase1_stats.render_encoders == 1 && phase1_stats.blit_encoders == 0 && phase1_stats.compute_encoders == 0;
    const bool encoders2 = phase2_stats.render_encoders == 1 && phase2_stats.blit_encoders >= 1 && phase2_stats.compute_encoders >= 1;
    return counters1 && counters2 && encoders1 && encoders2 && phase1_report.device_memory_model == phase2_report.device_memory_model;
}

}  // namespace
}  // namespace jage::rhi

JAGE_TEST_SCENE_PROBE("driver-floor", "rhi", &jage::rhi::probe_driver_floor);
