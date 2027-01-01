// CLI commands and the test-scene probe of the RHI.
#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <string>
#include <utility>
#include <vector>

#include "jage/rhi/device_class.hpp"
#include "jage/rhi/device_table.hpp"
#include "jage/core/command.hpp"
#include "jage/core/json.hpp"
#include "jage/core/probes.hpp"
#include "jage/platform/file.hpp"
#include "jage/platform/process.hpp"
#include "jage/platform/time.hpp"
#include "jage/rhi/rhi.hpp"
#include "rhi_commands_internal.hpp"
#include "jage/shaders/target.hpp"
#include "device_base.hpp"

namespace jage::rhi {
namespace {

std::string reference_dir() {
    std::string env;
    if (platform::get_env("JAGE_RHI_REFERENCE_DIR", env)) return env;
    const std::string exe = platform::executable_directory();
    for (const char* rel : {"../../engine/rhi/tests/ref", "../../../engine/rhi/tests/ref"}) {
        const std::string n = platform::normalize(platform::join(exe, rel));
        if (platform::is_directory(n)) return n;
    }
    return platform::normalize(platform::join(exe, "../../engine/rhi/tests/ref"));
}

namespace {
void print_classes(const DeviceFacts& facts) {
    std::printf("classes:\n");
    for (const DeviceClass c : device_classes()) {
        std::printf("%s: %s\n", std::string(device_class_name(c)).c_str(), meets_class(c, facts) ? "meets" : "lacks");
        for (const Requirement& r : class_requirements(c, facts))
            std::printf("  %s %s: %s%s\n", r.name.c_str(), r.needed.c_str(), r.value.c_str(), r.met ? "" : " (missing)");
    }
    DriverList list;
    std::string error;
    if (!engine_driver_list(list, error)) { std::printf("driver list: %s\n", error.c_str()); return; }
    const DriverVerdict v = judge_driver(list, facts, facts);
    if (v.notes.empty()) std::printf("driver list: no row acts on this device\n");
    for (const std::string& n : v.notes) std::printf("driver list: %s\n", n.c_str());
}

// The answers of this device as a row of the engine's tables (manual 08, "Device tables"): a row of the same device and shader code is replaced.
int add_to_tables(const std::string& file, const DeviceTable& answered) {
    std::vector<DeviceTable> tables;
    std::string text, error;
    if (platform::read_text(file, text) && !parse_device_tables(text, tables, error)) { std::printf("%s: %s\n", file.c_str(), error.c_str()); return 1; }
    const auto same = std::find_if(tables.begin(), tables.end(), [&](const DeviceTable& t) {
        return t.capabilities.device_name == answered.capabilities.device_name && t.capabilities.shader_code == answered.capabilities.shader_code;
    });
    const bool replaced = same != tables.end();
    if (replaced) *same = answered;
    else tables.push_back(answered);
    if (!platform::write_text(file, device_tables_text(tables))) { std::printf("cannot write %s\n", file.c_str()); return 1; }
    std::printf("%s of %s in %s, %zu devices\n", replaced ? "replaced the table" : "added the table", answered.capabilities.device_name.c_str(), file.c_str(), tables.size());
    return 0;
}

std::string match_text(const TableMatch& match) {
    if (match.device.empty()) return "this engine holds no table for a device of this shader code";
    if (match.differences.empty()) return "those of " + match.device;
    std::string text = "those of " + match.device + ", and this device is another in ";
    for (const std::string& d : match.differences) text += (&d == &match.differences.front() ? "" : ", ") + d;
    return text;
}
}  // namespace

int cmd_rhi_info(std::span<const std::string_view> args) {
    DeviceDesc dd;
    bool classes = false;
    bool memory = false;
    bool json = false;
    std::string profile, table_file;
    for (std::size_t i = 0; i < args.size(); ++i) {
        if (args[i] == "--backend" && i + 1 < args.size()) { dd.prefer_native = false; if (!parse_backend(args[++i], dd.backend)) { std::printf("unknown backend\n"); return 2; } }
        else if (args[i] == "--table" && i + 1 < args.size()) table_file = std::string(args[++i]);
        else if (args[i] == "--validation") dd.validation = true;
        else if (args[i] == "--classes") classes = true;
        else if (args[i] == "--memory") memory = true;
        else if (args[i] == "--json") json = true;
        else if (args[i] == "--device-class" && i + 1 < args.size()) {
            if (!parse_device_class(args[++i], dd.device_class) || dd.device_class == DeviceClass::None) { std::printf("--device-class takes vk13-heap, vk13-bounded, vk11, gl32, gl31 or gl30\n"); return 2; }
        } else if (args[i] == "--limit-profile" && i + 1 < args.size()) {
            profile = std::string(args[++i]);
        } else {
            std::printf("unknown argument %s\n", std::string(args[i]).c_str());
            return 2;
        }
    }
    dd.limit_profile = profile;
    const std::vector<Backend> backends = available_backends();
    std::unique_ptr<Device> dev = create_device(dd);
    if (dev == nullptr) {
        if (json) std::printf("%s\n", core::json::write(core::json::Value(core::json::Object{{"error", core::json::Value("no device")}})).c_str());
        else std::printf("no device\n");
        return 1;
    }
    const Capabilities& c = dev->capabilities();
    char now[21] = {};
    platform::format_utc(platform::wall_ns(), now);
    const DeviceTable answered = device_table(*dev, std::string_view(now).substr(0, 10));
    if (!table_file.empty()) return add_to_tables(table_file, answered);
    std::vector<DeviceTable> brought;
    std::string table_error;
    if (!engine_device_tables(c.shader_code, brought, table_error)) { std::printf("%s\n", table_error.c_str()); return 1; }
    const TableMatch match = closest_table(brought, answered);
    const TimelineObjects t = dev->timeline_objects();
    if (json) {
        using core::json::Array;
        using core::json::Object;
        using core::json::Value;
        Array backend_list;
        for (const Backend b : backends) backend_list.emplace_back(std::string(backend_name(b)));
        Object root{
            {"backends", Value(std::move(backend_list))},
            {"native", Value(std::string(backend_name(native_backend())))},
            {"shader_code", Value(std::string(shaders::target_name(shaders::target_for_code(c.shader_code))))},
            {"device", Value(c.device_name)},
            {"backend", Value(std::string(backend_name(c.backend)))},
            {"software", Value(c.software)},
            {"device_memory_bytes", Value(static_cast<std::int64_t>(c.device_memory))},
            {"async_copy", Value(c.async_copy)},
            {"copy_queue_family", Value(c.copy_queue_family == ~0u ? -1 : static_cast<std::int64_t>(c.copy_queue_family))},
            {"copy_whole_mips", Value(c.copy_whole_mips)},
            {"unified_memory", Value(c.unified_memory)},
            {"transient_attachments", Value(c.transient_attachments)},
            {"validation", Value(dev->validation())},
            {"device_class", Value(std::string(device_class_name(c.device_class)))},
            {"binding", Value(std::string(binding_model_name(c.binding)))},
            {"pipeline_cache", Value(dev->pipeline_cache_directory())},
            {"drawn_memory", Value(std::string(drawn_memory(*dev) == MemoryKind::Device ? "device" : "shared"))},
            {"start_shaders", Value(Object{{"table", Value(match.device)}, {"differences", Value(Array(match.differences.begin(), match.differences.end()))}})},
            {"timeline_objects", Value(Object{
                {"shared_events", Value(static_cast<std::int64_t>(t.shared_events))},
                {"drawables", Value(static_cast<std::int64_t>(t.drawables))},
                {"system_shared_events", Value(static_cast<std::int64_t>(t.system_shared_events))},
            })},
        };
        if (classes) {
            DeviceFacts facts = dev->facts();
            if (!facts.vulkan && !facts.gles) (void)vulkan_device_facts(facts, true);
            Object cls_obj;
            if (!facts.vulkan && !facts.gles) {
                cls_obj.emplace_back("available", Value(false));
                cls_obj.emplace_back("note", Value("the " + std::string(backend_name(c.backend)) + " device reports no driver facts"));
                cls_obj.emplace_back("classes", Value(Array{}));
                cls_obj.emplace_back("driver_notes", Value(Array{}));
            } else {
                cls_obj.emplace_back("available", Value(true));
                Array entries;
                for (const DeviceClass dc : device_classes()) {
                    Array reqs;
                    for (const Requirement& r : class_requirements(dc, facts)) {
                        reqs.emplace_back(Object{
                            {"name", Value(r.name)},
                            {"needed", Value(r.needed)},
                            {"value", Value(r.value)},
                            {"met", Value(r.met)},
                        });
                    }
                    entries.emplace_back(Object{
                        {"name", Value(std::string(device_class_name(dc)))},
                        {"meets", Value(meets_class(dc, facts))},
                        {"requirements", Value(std::move(reqs))},
                    });
                }
                cls_obj.emplace_back("classes", Value(std::move(entries)));
                DriverList list;
                std::string derror;
                Array driver_notes;
                if (!engine_driver_list(list, derror)) {
                    cls_obj.emplace_back("driver_error", Value(derror));
                } else {
                    const DriverVerdict v = judge_driver(list, facts, facts);
                    for (const std::string& n : v.notes) driver_notes.emplace_back(n);
                }
                cls_obj.emplace_back("driver_notes", Value(std::move(driver_notes)));
            }
            root.emplace_back("classes", Value(std::move(cls_obj)));
        }
        if (memory) {
            const MemoryTotals totals = dev->memory_totals();
            const std::vector<MemoryUse> by_name = dev->memory_by_name();
            Array entries;
            entries.reserve(by_name.size());
            for (const MemoryUse& u : by_name) {
                entries.emplace_back(Object{
                    {"name", Value(u.name)},
                    {"kind", Value(u.kind == MemoryUse::Kind::Texture ? "texture" : "buffer")},
                    {"bytes", Value(static_cast<std::int64_t>(u.bytes))},
                    {"count", Value(static_cast<std::int64_t>(u.count))},
                    {"deferred", Value(u.deferred)},
                    {"transient_reserved", Value(static_cast<std::int64_t>(u.transient_reserved))},
                    {"transient_committed", Value(static_cast<std::int64_t>(u.transient_committed))},
                });
            }
            root.emplace_back("memory", Value(Object{
                {"computed", Value(dev->memory_bytes_computed())},
                {"allocated_bytes", Value(static_cast<std::int64_t>(dev->allocated_bytes()))},
                {"totals", Value(Object{
                    {"texture_bytes", Value(static_cast<std::int64_t>(totals.texture_bytes))},
                    {"buffer_bytes", Value(static_cast<std::int64_t>(totals.buffer_bytes))},
                    {"deferred_bytes", Value(static_cast<std::int64_t>(totals.deferred_bytes))},
                    {"textures", Value(static_cast<std::int64_t>(totals.textures))},
                    {"buffers", Value(static_cast<std::int64_t>(totals.buffers))},
                })},
                {"by_name", Value(std::move(entries))},
            }));
        }
        std::printf("%s\n", core::json::write(Value(std::move(root))).c_str());
        return 0;
    }
    std::printf("backends:");
    for (const Backend b : backends) std::printf(" %s", std::string(backend_name(b)).c_str());
    std::printf("\nnative: %s\n", std::string(backend_name(native_backend())).c_str());
    std::printf("shader code: %s\n", shaders::target_name(shaders::target_for_code(c.shader_code)).data());
    std::printf("device: %s (%s%s)\nmemory: %llu MB, unified %d, transient attachments %d\nbindless %d timestamps %d frame-gpu-span %d async-compute %d mesh %d raytracing %d draw-count %d\nmax texture %u, validation %d\npipeline cache: %s\n",
                c.device_name.c_str(), std::string(backend_name(c.backend)).c_str(), c.software ? ", software" : "", static_cast<unsigned long long>(c.device_memory >> 20), c.unified_memory, c.transient_attachments, c.bindless, c.timestamps,
                c.frame_gpu_span, c.async_compute, c.mesh_shaders, c.raytracing, c.draw_count, c.max_texture_size, dev->validation(), dev->pipeline_cache_directory().c_str());
    std::printf("async-copy %d", c.async_copy);
    if (c.copy_queue_family != ~0u) std::printf(", copy queue family %u, %s", c.copy_queue_family, c.copy_whole_mips ? "whole mips only" : "partial images supported");
    std::printf("\n");
    std::printf("class: %s, binding %s, table textures %u, of them global %u\n", std::string(device_class_name(c.device_class)).c_str(), std::string(binding_model_name(c.binding)).c_str(),
                c.table_textures, c.table_global);
    std::printf("storage-buffers-graphics %d compute %d compute-buffers %d storage-textures %d indirect-draws %d base-instance %d hdr-targets %d vertex-capture %d texture-gather %d independent-blend %d program-binaries %d link-worker %d\n",
                c.storage_buffers_graphics, c.compute, c.compute_buffers, c.storage_textures, c.indirect_draws, c.base_instance, c.hdr_targets, c.vertex_capture, c.texture_gather, c.independent_blend, c.program_binaries,
                c.link_worker);
    std::printf("vertices and indices: %s\n", drawn_memory(*dev) == MemoryKind::Device ? "in the device's own memory, filled by copies" : "in memory shared with the CPU, written in place");
    std::printf("start shaders: %s\n", match_text(match).c_str());
    if (classes) {
        DeviceFacts facts = dev->facts();
        if (!facts.vulkan && !facts.gles) (void)vulkan_device_facts(facts, true);
        if (!facts.vulkan && !facts.gles) std::printf("classes: the %s device reports no driver facts\n", std::string(backend_name(c.backend)).c_str());
        else print_classes(facts);
    }
    std::printf("shared events: %u of the device, %u drawables", t.shared_events, t.drawables);
    if (t.system_shared_events != 0) std::printf(", %u of %u on this machine", t.system_shared_events, kSystemSharedEventLimit);
    std::printf("\n");
    if (memory) {
        const MemoryTotals totals = dev->memory_totals();
        const std::vector<MemoryUse> by_name = dev->memory_by_name();
        std::printf("memory totals (%s): textures %u (%llu B), buffers %u (%llu B), deferred %llu B, allocated %llu B\n",
                    dev->memory_bytes_computed() ? "computed" : "native",
                    totals.textures, static_cast<unsigned long long>(totals.texture_bytes),
                    totals.buffers, static_cast<unsigned long long>(totals.buffer_bytes),
                    static_cast<unsigned long long>(totals.deferred_bytes),
                    static_cast<unsigned long long>(dev->allocated_bytes()));
        for (const MemoryUse& u : by_name) {
            std::printf("  %-32s %-7s %12llu B (%u)%s",
                        u.name.c_str(), u.kind == MemoryUse::Kind::Texture ? "texture" : "buffer",
                        static_cast<unsigned long long>(u.bytes), u.count, u.deferred ? " deferred" : "");
            if (u.transient_reserved != 0)
                std::printf(" transient reserved %llu B committed %llu B",
                            static_cast<unsigned long long>(u.transient_reserved),
                            static_cast<unsigned long long>(u.transient_committed));
            std::printf("\n");
        }
    }
    return 0;
}

int cmd_rhi_reference(std::span<const std::string_view> args) {
    DeviceDesc dd;
    dd.validation = true;
    bool write = false;
    std::string dir = reference_dir();
    std::string only, profile, cache_dir;  // cache_dir: DeviceDesc::pipeline_cache_directory, empty for the user cache
    ReferenceOptions options;
    for (std::size_t i = 0; i < args.size(); ++i) {
        if (args[i] == "--backend" && i + 1 < args.size()) { dd.prefer_native = false; if (!parse_backend(args[++i], dd.backend)) { std::printf("unknown backend\n"); return 2; } }
        else if (args[i] == "--write") write = true;
        else if (args[i] == "--dir" && i + 1 < args.size()) dir = std::string(args[++i]);
        else if (args[i] == "--case" && i + 1 < args.size()) only = std::string(args[++i]);
        else if (args[i] == "--no-validation") dd.validation = false;
        else if (args[i] == "--pipeline-cache" && i + 1 < args.size()) cache_dir = std::string(args[++i]);
        else if (args[i] == "--profile" && i + 1 < args.size()) profile = std::string(args[++i]);
        else if (args[i] == "--texture-window" && i + 1 < args.size()) options.texture_window = static_cast<std::uint32_t>(std::strtoul(std::string(args[++i]).c_str(), nullptr, 10));
    }
    options.profile = profile;
    dd.pipeline_cache_directory = cache_dir;
    if (write && (!profile.empty() || options.texture_window != 0)) { std::printf("--write records the default profile only: the other runs must match the same images\n"); return 2; }
    std::unique_ptr<Device> dev = create_device(dd);
    if (dev == nullptr) { std::printf("no device\n"); return 1; }
    const bool raster = dev->capabilities().backend != Backend::Null;
    int failed = 0;
    if (write && !platform::create_directories(dir)) { std::printf("cannot create %s\n", dir.c_str()); return 1; }
    for (const ReferenceCase& c : reference_cases()) {
        if (!only.empty() && c.name != only) continue;
        if (c.needs_raster && !raster) { std::printf("  skip %s (needs a native backend)\n", std::string(c.name).c_str()); continue; }
        std::vector<std::uint8_t> out;
        std::string error;
        if (!render_reference(*dev, c, out, error, options)) { std::printf("  FAIL %s: %s\n", std::string(c.name).c_str(), error.c_str()); ++failed; continue; }
        const std::string file = platform::join(dir, std::string(c.name) + (c.compute ? ".bin" : ".rgba"));
        if (write) {
            if (!platform::write_file(file, out)) { std::printf("  FAIL %s: cannot write %s\n", std::string(c.name).c_str(), file.c_str()); ++failed; continue; }
            std::printf("  wrote %s (%zu bytes)\n", file.c_str(), out.size());
            continue;
        }
        std::vector<std::uint8_t> ref;
        if (!platform::read_file(file, ref)) { std::printf("  FAIL %s: no reference at %s (run jage rhi-reference --write)\n", std::string(c.name).c_str(), file.c_str()); ++failed; continue; }
        const std::size_t diff = compare_reference(out, ref, 1);
        if (diff != 0) {
            const std::string actual = platform::join(platform::temp_directory(), std::string(platform::kTempPrefix) + std::to_string(platform::current_process_id()) + "-rhi-" + std::string(c.name) + ".actual");  // per process: runs in parallel trees must not share it
            (void)platform::write_file(actual, out);
            std::printf("  FAIL %s: %zu bytes differ (actual written to %s)\n", std::string(c.name).c_str(), diff, actual.c_str());
            ++failed;
        } else {
            std::printf("  ok   %s\n", std::string(c.name).c_str());
        }
    }
    const FrameStats st = dev->frame_stats();
    std::printf("%s: %d failed; pipeline misses this run %u, archives looked up %u\n", std::string(backend_name(dev->capabilities().backend)).c_str(), failed, st.pipeline_misses,
                st.pipeline_archive_lookups);
    dev->pipeline_cache_flush();
    return failed == 0 ? 0 : 1;
}

int bench_uploads_command(std::span<const std::string_view> args) {
    DeviceDesc dd;
    dd.name = "rhi-bench";
    UploadBench spec;
    for (std::size_t i = 1; i < args.size(); ++i) {
        const bool has = i + 1 < args.size();
        const std::string next = has ? std::string(args[i + 1]) : std::string();
        if (args[i] == "--backend" && has) { dd.prefer_native = false; if (!parse_backend(next, dd.backend)) { std::printf("unknown backend\n"); return 2; } ++i; }
        else if (args[i] == "--runs" && has) { spec.runs = static_cast<std::uint32_t>(std::strtoul(next.c_str(), nullptr, 10)); ++i; }
        else if (args[i] == "--busy-copies" && has) { spec.busy_copies = static_cast<std::uint32_t>(std::strtoul(next.c_str(), nullptr, 10)); ++i; }
        else { std::printf("unknown argument %s\n", std::string(args[i]).c_str()); return 2; }
    }
    std::unique_ptr<Device> dev = create_device(dd);
    if (dev == nullptr || dev->capabilities().backend == Backend::Null) { std::printf("no native GPU backend\n"); return 1; }
    std::printf("%s, %s: %u runs a case, busy batch %u copies of 256 MiB\n", std::string(backend_name(dev->capabilities().backend)).c_str(), dev->capabilities().device_name.c_str(), spec.runs, spec.busy_copies);
    if (dev->capabilities().software)
        std::printf("a software rasteriser: its queue runs work on the CPU at submit, so 'behind it' takes the busy batch's length and says nothing about a wait\n");
    for (const UploadBenchCase& c : upload_bench_cases()) {
        std::vector<UploadBenchRun> runs;
        std::string error;
        if (!bench_uploads(*dev, spec, c, runs, error)) { std::printf("%s: %s\n", c.name.c_str(), error.c_str()); return 1; }
        for (std::size_t i = 0; i < runs.size(); ++i) {
            const UploadBenchRun& r = runs[i];
            const auto span = [](double v) { char t[48]; std::snprintf(t, sizeof t, "%.3f ms", v); return v < 0 ? std::string("not measured on this backend") : std::string(t); };
            std::printf("%s, run %zu: create with data idle %.3f ms; busy batch %.2f ms, create with data behind it %.3f ms; staged copy CPU %.3f ms, to completion %.3f ms, GPU span %s; "
                        "through FrameUploads CPU %.3f ms, GPU span %s\n",
                        c.name.c_str(), i + 1, r.create_idle_ms, r.busy_ms, r.create_busy_ms, r.staged_cpu_ms, r.copy_roundtrip_ms, span(r.copy_gpu_ms).c_str(), r.frame_uploads_cpu_ms, span(r.frame_uploads_gpu_ms).c_str());
        }
    }
    return 0;
}

int cmd_rhi_bench(std::span<const std::string_view> args) {
    if (!args.empty() && args[0] == "uploads") return bench_uploads_command(args);
    if (args.empty() || args[0] != "empty-indirect") { if (const core::Command* c = core::find_command("rhi-bench")) std::printf("%s", core::usage_text(*c).c_str()); return 2; }
    DeviceDesc dd;
    dd.name = "rhi-bench";
    EmptyIndirectBench spec;
    for (std::size_t i = 1; i < args.size(); ++i) {
        const bool has = i + 1 < args.size();
        const std::string next = has ? std::string(args[i + 1]) : std::string();
        if (args[i] == "--backend" && has) { dd.prefer_native = false; if (!parse_backend(next, dd.backend)) { std::printf("unknown backend\n"); return 2; } ++i; }
        else if (args[i] == "--draws" && has) { spec.draws = static_cast<std::uint32_t>(std::strtoul(next.c_str(), nullptr, 10)); ++i; }
        else if (args[i] == "--frames" && has) { spec.frames = static_cast<std::uint32_t>(std::strtoul(next.c_str(), nullptr, 10)); ++i; }
        else if (args[i] == "--size" && has && std::sscanf(next.c_str(), "%ux%u", &spec.width, &spec.height) == 2) ++i;
        else { std::printf("unknown argument %s\n", std::string(args[i]).c_str()); return 2; }
    }
    std::unique_ptr<Device> dev = create_device(dd);
    if (dev == nullptr || dev->capabilities().backend == Backend::Null) { std::printf("no native GPU backend\n"); return 1; }
    EmptyIndirectResult r;
    std::string error;
    if (!bench_empty_indirect(*dev, spec, r, error)) { std::printf("%s\n", error.c_str()); return 1; }
    const double added = r.draws_gpu_ms - r.empty_gpu_ms;
    std::printf("%s, %ux%u, %u frames: %u indirect draws of zero instances: GPU %.4f ms against %.4f ms for the empty pass (%+.4f ms, %.2f ns a draw); recording %.1f us (%.2f ns a draw)\n",
                std::string(backend_name(dev->capabilities().backend)).c_str(), spec.width, spec.height, r.frames, spec.draws, r.draws_gpu_ms, r.empty_gpu_ms, added, added * 1e6 / spec.draws, r.record_us, r.record_us * 1e3 / spec.draws);
    return 0;
}

// jage rhi-pipelines: the options, the described list, its printing
struct PipelinesOptions {
    std::string list, minus;
    bool json = false;
};
struct PipelinesResult {
    int code = 0;
    std::string error;
    std::vector<ListedPipeline> pipelines;
    std::vector<std::string> lines;  // sorted
};

bool parse_pipelines(std::span<const std::string_view> args, PipelinesOptions& o, std::string& error) {
    for (const std::string_view a : args) o.json = o.json || a == "--json";
    for (std::size_t i = 0; i < args.size(); ++i) {
        if (args[i] == "--json") continue;
        if (args[i] == "--minus") {
            if (i + 1 >= args.size() || args[i + 1].starts_with("--")) { error = "--minus takes a list file"; return false; }
            o.minus = std::string(args[++i]);
        } else if (!args[i].starts_with("--") && o.list.empty()) o.list = std::string(args[i]);
        else { error = "unknown argument " + std::string(args[i]); return false; }
    }
    if (o.list.empty()) { error = "no pipeline list given"; return false; }
    return true;
}

PipelinesResult run_pipelines(const PipelinesOptions& o) {
    PipelinesResult r;
    std::vector<std::uint8_t> list, minus;
    std::string refused = detail::read_pipeline_list_file(o.list, list);
    if (refused.empty() && !o.minus.empty()) refused = detail::read_pipeline_list_file(o.minus, minus);
    if (!refused.empty()) {
        r.code = 1;
        r.error = std::move(refused);
        return r;
    }
    const std::vector<std::uint8_t> shown = o.minus.empty() ? list : subtract_pipeline_lists(list, minus);
    std::vector<ListedPipeline> described = describe_pipeline_list(shown);
    std::vector<std::string> lines;
    for (const ListedPipeline& p : described) lines.push_back(listed_pipeline_line(p));
    std::vector<std::size_t> order(described.size());
    for (std::size_t i = 0; i < order.size(); ++i) order[i] = i;
    std::stable_sort(order.begin(), order.end(), [&](std::size_t a, std::size_t b) { return lines[a] < lines[b]; });
    for (const std::size_t i : order) {
        r.pipelines.push_back(std::move(described[i]));
        r.lines.push_back(std::move(lines[i]));
    }
    return r;
}

void print_pipelines(const PipelinesOptions& o, const PipelinesResult& r) {
    using core::json::Value;
    if (o.json) {
        if (r.code != 0) {
            const Value error(core::json::Object{{"code", Value(r.code)}, {"status", Value(r.code == 1 ? "refused" : "usage")}, {"message", Value(r.error)}});
            std::printf("%s\n", core::json::write(Value(core::json::Object{{"error", error}})).c_str());
            return;
        }
        core::json::Array items;
        for (std::size_t i = 0; i < r.pipelines.size(); ++i) {
            const ListedPipeline& p = r.pipelines[i];
            core::json::Array colors, captures;
            for (const Format f : p.color_formats) colors.emplace_back(std::string(format_name(f)));
            for (const std::string& c : p.capture_outputs) captures.emplace_back(c);
            items.emplace_back(core::json::Object{{"compute", Value(p.compute)}, {"first_key", Value(pipeline_key_hex(p.first_key))}, {"second_key", Value(pipeline_key_hex(p.second_key))},
                                                  {"first_entry", Value(p.first_entry)}, {"second_entry", Value(p.second_entry)}, {"first_binding", Value(p.first_binding)},
                                                  {"attributes", Value(static_cast<std::int64_t>(p.attributes))}, {"samples", Value(static_cast<std::int64_t>(p.samples))},
                                                  {"color_formats", Value(std::move(colors))}, {"depth_format", Value(std::string(format_name(p.depth_format)))},
                                                  {"depth_test", Value(p.depth_test)}, {"depth_write", Value(p.depth_write)},
                                                  {"stencil_enabled", Value(p.stencil_enabled)}, {"alpha_to_coverage", Value(p.alpha_to_coverage)},
                                                  {"capture_outputs", Value(std::move(captures))},
                                                  {"cull", Value(p.cull == CullMode::Back ? "back" : p.cull == CullMode::Front ? "front" : "none")}, {"line", Value(r.lines[i])}});
        }
        const std::int64_t count = static_cast<std::int64_t>(r.pipelines.size());
        std::printf("%s\n", core::json::write(Value(core::json::Object{{"pipelines", Value(std::move(items))}, {"count", Value(count)}})).c_str());
        return;
    }
    if (r.code != 0) { std::printf("%s\n", r.error.c_str()); return; }
    for (const std::string& line : r.lines) std::printf("%s\n", line.c_str());
    std::printf("%zu pipelines\n", r.lines.size());
}

int cmd_rhi_pipelines(std::span<const std::string_view> args) {
    PipelinesOptions o;
    std::string error;
    if (!parse_pipelines(args, o, error)) {
        PipelinesResult usage;
        usage.code = 2;
        usage.error = error;
        print_pipelines(o, usage);
        if (!o.json) if (const core::Command* c = core::find_command("rhi-pipelines")) std::printf("%s", core::usage_text(*c).c_str());
        return 2;
    }
    const PipelinesResult r = run_pipelines(o);
    print_pipelines(o, r);
    return r.code;
}

bool probe_reference_set() {
    const std::string dir = reference_dir();
    const auto stored = [](const ReferenceCase& c) { return std::string(c.name) + (c.compute ? ".bin" : ".rgba"); };
    for (const ReferenceCase& c : reference_cases())
        if (const std::string file = platform::join(dir, stored(c)); !platform::exists(file)) return core::probe_lacks("the stored reference " + stored(c), "there is no file " + file);
    const auto fail = [](const std::string& what) {
        core::emit(core::Severity::Error, "rhi", "reference-set: " + what);
        return false;
    };
    DeviceDesc dd;
    dd.validation = true;
    std::unique_ptr<Device> dev = create_device(dd);
    if (dev == nullptr) return fail("no device was made");
    const bool raster = dev->capabilities().backend != Backend::Null;
    for (const ReferenceCase& c : reference_cases()) {
        if (c.needs_raster && !raster) continue;
        std::vector<std::uint8_t> out, ref;
        std::string error;
        if (!render_reference(*dev, c, out, error)) return fail(std::string(c.name) + " was not drawn: " + error);
        if (!platform::read_file(platform::join(dir, stored(c)), ref)) return fail("cannot read " + stored(c) + " in " + dir);
        if (const std::size_t differ = compare_reference(out, ref, 1); differ != 0) return fail(std::to_string(differ) + " bytes differ from " + stored(c));
    }
    return true;
}

// The external-backend plug-in point: a console build creates the registered backend, elsewhere a probe backend.
bool probe_external_backend() {
    DeviceDesc dd;
    dd.backend = Backend::External;
    dd.prefer_native = false;
    if (has_external_backend()) return create_device(dd) != nullptr;
    register_external_backend(ExternalBackendDesc{"probe", &create_null_device, false});
    std::unique_ptr<Device> dev = create_device(dd);
    Backend parsed = Backend::Null;
    const bool ok = dev != nullptr && parse_backend("probe", parsed) && parsed == Backend::External && backend_name(Backend::External) == "probe" && native_backend() != Backend::External;
    dev.reset();
    unregister_external_backend();
    return ok && !has_external_backend();
}

}  // namespace

namespace detail {

// Empty when the file is a list of this engine; else why not: another format of the family named, or no list at all.
std::string read_pipeline_list_file(const std::string& file, std::vector<std::uint8_t>& out) {
    if (!platform::read_file(file, out)) { out.clear(); return file + " is not a pipeline list"; }
    if (is_pipeline_list(out)) return {};
    if (const std::string format = pipeline_list_format_of(out); !format.empty()) return file + " is in format " + format + "; this engine reads " + std::string(pipeline_list_format());
    return file + " is not a pipeline list";
}

}  // namespace detail
}  // namespace jage::rhi

JAGE_COMMAND("rhi-bench", "rhi", "time what the GPU and the CPU spend on indexed indirect draws of zero instances against an empty render pass, or on texture uploads with and without a wait", "empty-indirect [--draws N] [--frames N] [--size WxH] [--backend <b>] | uploads [--runs N] [--busy-copies N] [--backend <b>]", &jage::rhi::cmd_rhi_bench, None,
             {.values = "draws frames size backend runs busy-copies"});
JAGE_TEST_SCENE_PROBE("external-backend", "rhi", &jage::rhi::probe_external_backend);
JAGE_COMMAND("rhi-info", "rhi", "print the available backends, the device capabilities and its class; --classes: each class's requirements with the device's values; --memory: memory totals and allocations by name; --table: this device's answers as a row of a file of device tables", "[--backend null|metal|d3d12|vulkan|<external>] [--validation] [--classes] [--memory] [--json] [--table <file>] [--device-class <class>] [--limit-profile <name>]", &jage::rhi::cmd_rhi_info, None,
             {.values = "backend device-class limit-profile", .paths = "table", .flags = "validation classes memory json"});
JAGE_COMMAND("rhi-pipelines", "rhi", "print the pipelines of a pipeline list by their shaders' entries, or those one list holds and another does not", "<list file> [--minus <list file>] [--json]", &jage::rhi::cmd_rhi_pipelines, None,
             {.paths = "minus", .flags = "json"});
JAGE_COMMAND("rhi-reference", "rhi", "render the reference set and compare with (or write) the stored images", "[--backend <b>] [--write] [--dir <ref dir>] [--case <name>] [--no-validation] [--profile <name>] [--texture-window <n>] [--pipeline-cache <dir>]", &jage::rhi::cmd_rhi_reference, None,
             {.values = "backend case profile texture-window", .paths = "dir pipeline-cache", .flags = "write no-validation"});
JAGE_TEST_SCENE_PROBE("reference-set", "rhi", &jage::rhi::probe_reference_set);
