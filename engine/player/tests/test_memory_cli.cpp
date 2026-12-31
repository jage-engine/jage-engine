// cli.memory: memory_budget(), jage memory --report, strict --check, refusals and a --memory target no file can take (manual 26, "Memory budget").
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <memory>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "jage/core/json.hpp"
#include "jage/core/memory.hpp"
#include "jage/core/profiler.hpp"
#include "jage/ecs/ecs.hpp"
#include "jage/platform/file.hpp"
#include "jage/platform/adapter.hpp"
#include "jage/platform/process.hpp"
#include "jage/player/player.hpp"
#include "jage/rhi/rhi.hpp"
#include "jage/scene/document.hpp"
#include "jage/scene/project.hpp"
#include "jage/test/rhi.hpp"
#include "jage/test/test.hpp"

namespace p = jage::platform;
namespace pl = jage::player;
using jage::core::json::Value;

namespace {

constexpr std::uint64_t kMiB = 1ull << 20;

std::string jage_exe() {
    std::string env;
    if (p::get_env("JAGE_EXE", env) && !env.empty()) return env;
    const std::string dir = p::executable_directory();
    for (const char* rel : {"../../../cli/jage", "../../../cli/jage.exe", "../../cli/jage", "../../cli/jage.exe"}) {
        const std::string cand = p::normalize(p::join(dir, rel));
        if (p::exists(cand)) return cand;
    }
    return {};
}

p::ProcessResult run_jage(std::initializer_list<std::string_view> args) {
    const std::string exe = jage_exe();
    std::vector<std::string> owned;
    owned.reserve(args.size() + 1);
    for (const std::string_view a : args) owned.emplace_back(a);
    owned.emplace_back("--batch-mode");
    std::vector<std::string_view> views;
    views.reserve(owned.size());
    for (const std::string& s : owned) views.emplace_back(s);
    p::ProcessResult r;
    const std::pair<std::string, std::string> env[] = {{"CI", "1"}, {"JAGE_BATCH", "1"}};
    (void)p::run_process(p::ProgramClass::Engine, exe, views, r, {}, env);
    return r;
}

std::string make_report_json(std::string_view backend, std::string_view tier, std::uint32_t width, std::uint32_t height, std::uint64_t frames,
                             std::uint64_t heap, std::string_view heap_source, std::uint64_t device, std::string_view device_source,
                             int owner_count = 2, std::string_view budget_tier = {}, bool dynamic_gi = false, std::uint64_t clipmap_bytes = 0) {
    std::string rows = "[";
    for (int i = 0; i < owner_count; ++i) {
        if (i != 0) rows += ",";
        const std::uint64_t bytes = static_cast<std::uint64_t>(owner_count - i) * kMiB;
        rows += "{\"name\":\"owner-" + std::to_string(i + 1) + "\",\"subsystem\":\"rhi\",\"kind\":\"device\",\"bytes\":" +
                std::to_string(bytes) + ",\"count\":1,\"deferred\":false,\"transient_reserved\":0,\"rule\":\"test\"}";
    }
    rows += "]";
    const std::uint64_t owned = heap + device;
    const std::uint64_t budget = pl::memory_budget(budget_tier.empty() ? tier : budget_tier, width, height, dynamic_gi).total;
    std::string s = "{\"format\":\"jage-memory-1\",\"backend\":\"" + std::string(backend) + "\",\"quality_tier\":\"" + std::string(tier) + "\"";
    if (!budget_tier.empty() && budget_tier != tier) s += ",\"budget_tier\":\"" + std::string(budget_tier) + "\"";
    s += ",\"width\":" + std::to_string(width) + ",\"height\":" + std::to_string(height) + ",\"frames\":" + std::to_string(frames) +
         ",\"heap_bytes\":" + std::to_string(heap) + ",\"heap_source\":\"" + std::string(heap_source) +
         "\",\"device_bytes\":" + std::to_string(device) + ",\"device_source\":\"" + std::string(device_source) +
         "\",\"engine_owned_bytes\":" + std::to_string(owned) + ",\"footprint_bytes\":" + std::to_string(owned + 32 * kMiB) +
         ",\"dynamic_gi\":" + std::string(dynamic_gi ? "true" : "false") + ",\"clipmap_bytes\":" + std::to_string(clipmap_bytes) +
         ",\"budget_bytes\":" + std::to_string(budget) + ",\"rows\":" + rows + "}\n";
    return s;
}

bool validate_driver_floor_detail(const Value& detail, bool& is_null) {
    is_null = false;
    if (detail.type() != jage::core::json::Type::Object) return false;
    const Value* backend = detail.find("backend");
    if (backend == nullptr || backend->type() != jage::core::json::Type::String) return false;
    jage::rhi::Backend parsed{};
    if (!jage::rhi::parse_backend(backend->as_string(), parsed)) return false;
    if (parsed == jage::rhi::Backend::Null) {
        is_null = true;
        return true;
    }
    const auto field_int = [&](const char* key, std::int64_t& out) {
        const Value* v = detail.find(key);
        if (v == nullptr || v->type() != jage::core::json::Type::Int) return false;
        out = v->as_int();
        return true;
    };
    const auto field_gt_zero = [&](const char* key) {
        std::int64_t val = 0;
        return field_int(key, val) && val > 0;
    };
    const auto field_eq = [&](const char* key, std::int64_t want) {
        std::int64_t val = 0;
        return field_int(key, val) && val == want;
    };
    const auto field_str = [&](const char* key, std::string_view& out) {
        const Value* v = detail.find(key);
        if (v == nullptr || v->type() != jage::core::json::Type::String) return false;
        out = v->as_string();
        return true;
    };
    std::int64_t software = -1, unified = -1, m1 = -1, m2 = -1;
    std::string_view model, r1, r2;
    if (!field_int("device_software", software) || (software != 0 && software != 1)) return false;
    if (!field_int("device_unified_memory", unified) || (unified != 0 && unified != 1)) return false;
    if (!field_str("device_memory_model", model)) return false;
    if (!field_int("phase1_floor_measured", m1) || (m1 != 0 && m1 != 1)) return false;
    if (!field_int("phase2_floor_measured", m2) || (m2 != 0 && m2 != 1)) return false;
    if (!field_str("phase1_floor_reason", r1) || !field_str("phase2_floor_reason", r2)) return false;
    if (!field_gt_zero("phase1_footprint_bytes") || !field_gt_zero("phase2_footprint_bytes")) return false;
    if (!field_gt_zero("phase1_heap_bytes") || !field_gt_zero("phase2_heap_bytes")) return false;
    if (!field_gt_zero("phase1_device_bytes") || !field_gt_zero("phase2_device_bytes")) return false;
    if (!field_gt_zero("phase1_engine_owned_bytes") || !field_gt_zero("phase2_engine_owned_bytes")) return false;
    if (!field_eq("phase1_render_encoders", 1) || !field_eq("phase1_blit_encoders", 0) || !field_eq("phase1_compute_encoders", 0)) return false;
    if (!field_eq("phase2_render_encoders", 1) || !field_gt_zero("phase2_blit_encoders") || !field_gt_zero("phase2_compute_encoders")) return false;
    const auto check_floor = [&](std::string_view want_model, std::int64_t want_measured, std::string_view want_reason) {
        if (model != want_model || m1 != want_measured || m2 != want_measured || r1 != want_reason || r2 != want_reason) return false;
        return want_measured == 1 ? (field_gt_zero("phase1_floor_bytes") && field_gt_zero("phase2_floor_bytes"))
                                  : (field_eq("phase1_floor_bytes", 0) && field_eq("phase2_floor_bytes", 0));
    };
    switch (parsed) {
        case jage::rhi::Backend::Metal:
            if (software == 1) return check_floor("software_host_memory", 0, "software_host_memory_device");
#if defined(__APPLE__) && defined(__aarch64__)
            if (unified != 1) return false;
#endif
            return unified == 1 ? check_floor("unified_footprint", 1, "measured")
                                : check_floor("separate_device_memory", 0, "footprint_excludes_device_memory");
        case jage::rhi::Backend::Vulkan:
        case jage::rhi::Backend::D3D12:
        case jage::rhi::Backend::WebGpu:
        case jage::rhi::Backend::Gles:
            return software == 1 ? check_floor("software_host_memory", 0, "software_host_memory_device")
                                 : check_floor("separate_device_memory", 0, "footprint_excludes_device_memory");
        case jage::rhi::Backend::External: {
            jage::core::DeviceMemoryModel ext_model = jage::core::DeviceMemoryModel::None;
            if (!jage::core::device_memory_model_from_name(model, ext_model) || ext_model == jage::core::DeviceMemoryModel::None) return false;
            if (ext_model == jage::core::DeviceMemoryModel::UnifiedFootprint) return check_floor("unified_footprint", 1, "measured");
            if (ext_model == jage::core::DeviceMemoryModel::SeparateDeviceMemory) return check_floor("separate_device_memory", 0, "footprint_excludes_device_memory");
            if (ext_model == jage::core::DeviceMemoryModel::SoftwareHostMemory) return check_floor("software_host_memory", 0, "software_host_memory_device");
            return false;
        }
        case jage::rhi::Backend::Null: return true;
    }
    return false;
}

Value make_synthetic_floor_detail(std::string_view backend, std::int64_t software, std::int64_t unified, std::string_view model,
                                  std::int64_t m1, std::string_view r1, std::int64_t f1, std::int64_t m2, std::string_view r2, std::int64_t f2) {
    jage::core::json::Object o;
    o.emplace_back("backend", Value(std::string(backend)));
    o.emplace_back("device_software", Value(software));
    o.emplace_back("device_unified_memory", Value(unified));
    o.emplace_back("device_memory_model", Value(std::string(model)));
    o.emplace_back("phase1_floor_measured", Value(m1));
    o.emplace_back("phase1_floor_reason", Value(std::string(r1)));
    o.emplace_back("phase1_floor_bytes", Value(f1));
    o.emplace_back("phase1_footprint_bytes", Value(std::int64_t{116'154'368}));
    o.emplace_back("phase1_heap_bytes", Value(std::int64_t{41'936'736}));
    o.emplace_back("phase1_committed_bytes", Value(std::int64_t{0}));
    o.emplace_back("phase1_device_bytes", Value(std::int64_t{134'217'728}));
    o.emplace_back("phase1_engine_owned_bytes", Value(std::int64_t{176'154'464}));
    o.emplace_back("phase1_render_encoders", Value(std::int64_t{1}));
    o.emplace_back("phase1_blit_encoders", Value(std::int64_t{0}));
    o.emplace_back("phase1_compute_encoders", Value(std::int64_t{0}));
    o.emplace_back("phase2_floor_measured", Value(m2));
    o.emplace_back("phase2_floor_reason", Value(std::string(r2)));
    o.emplace_back("phase2_floor_bytes", Value(f2));
    o.emplace_back("phase2_footprint_bytes", Value(std::int64_t{116'740'096}));
    o.emplace_back("phase2_heap_bytes", Value(std::int64_t{41'941'024}));
    o.emplace_back("phase2_committed_bytes", Value(std::int64_t{0}));
    o.emplace_back("phase2_device_bytes", Value(std::int64_t{134'217'728}));
    o.emplace_back("phase2_engine_owned_bytes", Value(std::int64_t{176'158'752}));
    o.emplace_back("phase2_render_encoders", Value(std::int64_t{1}));
    o.emplace_back("phase2_blit_encoders", Value(std::int64_t{1}));
    o.emplace_back("phase2_compute_encoders", Value(std::int64_t{1}));
    return Value(std::move(o));
}

std::unique_ptr<jage::rhi::Device> synthetic_external_factory(const jage::rhi::DeviceDesc&) { return {}; }

}  // namespace

JAGE_TEST(memory_cli, memory_budget_matches_the_decided_tier_formula) {
    const pl::MemoryBudget low720 = pl::memory_budget("low", 1280, 720);
    const pl::MemoryBudget med720 = pl::memory_budget("medium", 1280, 720);
    const pl::MemoryBudget high720 = pl::memory_budget("high", 1280, 720);
    const pl::MemoryBudget high1080 = pl::memory_budget("high", 1920, 1080);
    const pl::MemoryBudget unknown = pl::memory_budget("ultra", 1280, 720);
    JAGE_CHECK(low720.fixed == 64 * kMiB && low720.per_pixel == 28 && low720.total == 64 * kMiB + 28ull * 1280 * 720);
    JAGE_CHECK(med720.fixed == 96 * kMiB && med720.per_pixel == 68 && med720.total == 96 * kMiB + 68ull * 1280 * 720);
    JAGE_CHECK(high720.fixed == 224 * kMiB && high720.per_pixel == 108 && high720.total == 224 * kMiB + 108ull * 1280 * 720);
    JAGE_CHECK(high1080.total == 224 * kMiB + 108ull * 1920 * 1080);
    JAGE_CHECK(unknown.total == 0 && unknown.fixed == 0 && unknown.per_pixel == 0);
}

JAGE_TEST(memory_cli, process_report_and_strict_check_enforcements) {
    JAGE_CHECK(!jage_exe().empty());
    p::ScopedTempDir tmp("memory-cli");

    // Process-only report works in text and JSON; --check without project/report is refused (exit 2).
    {
        const p::ProcessResult text = run_jage({"memory"});
        JAGE_CHECK(text.exit_code == 0 && text.stdout_text.find("heap in use:") != std::string::npos && text.stdout_text.find("heap (not named)") != std::string::npos);
        const p::ProcessResult js = run_jage({"memory", "--json"});
        Value root;
        jage::core::json::ParseError perr;
        JAGE_CHECK(js.exit_code == 0 && jage::core::json::parse(js.stdout_text, root, perr) && root.find("format") != nullptr && root.find("format")->as_string() == "jage-memory-1");
        const p::ProcessResult no_src = run_jage({"memory", "--check"});
        JAGE_CHECK(no_src.exit_code == 2);
        const p::ProcessResult ceilings = run_jage({"memory", "--ceilings", "x.json"});
        JAGE_CHECK(ceilings.exit_code == 2);
    }

    // Inside budget passes (exit 0).
    const std::string pass_file = tmp.child("pass.json");
    JAGE_CHECK(p::write_text(pass_file, make_report_json("metal", "medium", 1280, 720, 600, 40 * kMiB, "malloc_zone_statistics", 100 * kMiB, "MTLDevice.currentAllocatedSize")));
    {
        const p::ProcessResult r = run_jage({"memory", "--report", pass_file, "--tier", "medium", "--size", "1280x720", "--frames", "600", "--backend", "metal", "--check"});
        JAGE_CHECK(r.exit_code == 0 && r.stdout_text.find("ok: engine-owned") != std::string::npos);
    }

    // Over budget fails (exit 1) naming measured value, budget with formula, excess and top 10 owners.
    const std::string over_file = tmp.child("over.json");
    JAGE_CHECK(p::write_text(over_file, make_report_json("metal", "medium", 1280, 720, 600, 60 * kMiB, "malloc_zone_statistics", 140 * kMiB, "MTLDevice.currentAllocatedSize", 12)));
    {
        const p::ProcessResult r = run_jage({"memory", "--report", over_file, "--check"});
        JAGE_CHECK(r.exit_code == 1);
        JAGE_CHECK(r.stdout_text.find("200.00 MiB") != std::string::npos);
        JAGE_CHECK(r.stdout_text.find("96 MiB + 68 B/px * 1280x720") != std::string::npos);
        const std::size_t top_pos = r.stdout_text.find("top owners:");
        JAGE_CHECK(top_pos != std::string::npos);
        const std::string top = top_pos != std::string::npos ? r.stdout_text.substr(top_pos) : std::string();
        JAGE_CHECK(top.find("owner-1") != std::string::npos && top.find("owner-10") != std::string::npos);
        JAGE_CHECK(top.find("owner-11") == std::string::npos && top.find("owner-12") == std::string::npos);
    }

    // A device's textures and buffers of one name are told apart, and a row whose "texture" is no flag is refused.
    const std::string kinds_file = tmp.child("kinds.json"), wrong_file = tmp.child("wrong-kind.json");
    std::string kinds = make_report_json("metal", "medium", 1280, 720, 600, 40 * kMiB, "malloc_zone_statistics", 100 * kMiB, "MTLDevice.currentAllocatedSize"), wrong = kinds;
    const std::string flag = "\"deferred\":false";
    kinds.insert(kinds.find(flag), "\"texture\":true,");
    wrong.insert(wrong.find(flag), "\"texture\":1,");
    JAGE_CHECK(p::write_text(kinds_file, kinds) && p::write_text(wrong_file, wrong));
    {
        const p::ProcessResult r = run_jage({"memory", "--report", kinds_file}), refused = run_jage({"memory", "--report", wrong_file});
        const std::string_view text = r.stdout_text;
        const auto line = [&](std::string_view name) { const std::size_t at = text.find(name); return at == std::string_view::npos ? std::string_view() : text.substr(at, text.find('\n', at) - at); };
        JAGE_CHECK(r.exit_code == 0 && line("owner-1 ").find(" texture ") != std::string_view::npos && line("owner-2 ").find(" buffer ") != std::string_view::npos);
        JAGE_CHECK(refused.exit_code != 0 && (refused.stdout_text + refused.stderr_text).find("invalid row entry") != std::string::npos);
    }

    // 0-counting backend refuses with exit 1 ("engine-owned memory is not counted on this backend").
    const std::string no_heap = tmp.child("no_heap.json");
    const std::string no_dev = tmp.child("no_dev.json");
    JAGE_CHECK(p::write_text(no_heap, make_report_json("metal", "low", 1280, 720, 600, 0, "unknown", 20 * kMiB, "MTLDevice.currentAllocatedSize")));
    JAGE_CHECK(p::write_text(no_dev, make_report_json("metal", "low", 1280, 720, 600, 20 * kMiB, "malloc_zone_statistics", 0, "none")));
    {
        const p::ProcessResult rh = run_jage({"memory", "--report", no_heap, "--check"});
        const p::ProcessResult rd = run_jage({"memory", "--report", no_dev, "--check"});
        JAGE_CHECK(rh.exit_code == 1 && rh.stdout_text.find("engine-owned memory is not counted on this backend") != std::string::npos);
        JAGE_CHECK(rd.exit_code == 1 && rd.stdout_text.find("engine-owned memory is not counted on this backend") != std::string::npos);
    }

    // Wrong tier, wrong size, wrong backend or fewer frames refused with exit 2.
    {
        JAGE_CHECK(run_jage({"memory", "--report", pass_file, "--tier", "low", "--check"}).exit_code == 2);
        JAGE_CHECK(run_jage({"memory", "--report", pass_file, "--size", "1920x1080", "--check"}).exit_code == 2);
        JAGE_CHECK(run_jage({"memory", "--report", pass_file, "--backend", "vulkan", "--check"}).exit_code == 2);
        JAGE_CHECK(run_jage({"memory", "--report", pass_file, "--frames", "601", "--check"}).exit_code == 2);
    }

    // Headless / null / server reports are refused by --check with exit 2.
    const std::string headless_file = tmp.child("headless.json");
    JAGE_CHECK(p::write_text(headless_file, make_report_json("none", "medium", 1280, 720, 600, 40 * kMiB, "malloc_zone_statistics", 0, "none")));
    {
        const p::ProcessResult r = run_jage({"memory", "--report", headless_file, "--check"});
        JAGE_CHECK(r.exit_code == 2);
    }

    // Custom project tier resolves its budget via budget_tier.
    const std::string custom_file = tmp.child("custom.json");
    JAGE_CHECK(p::write_text(custom_file, make_report_json("metal", "cinematic", 1280, 720, 600, 40 * kMiB, "malloc_zone_statistics", 100 * kMiB, "MTLDevice.currentAllocatedSize", 2, "medium")));
    {
        const p::ProcessResult r = run_jage({"memory", "--report", custom_file, "--tier", "cinematic", "--check"});
        JAGE_CHECK(r.exit_code == 0);
    }

    // Committed virtual pages count into engine_owned_bytes and appear in top owners when over budget.
    const std::string committed_over = tmp.child("committed-over.json");
    const std::uint64_t heap_c = 40 * kMiB, comm_c = 30 * kMiB, dev_c = 100 * kMiB;
    const std::string committed_json =
        "{\"format\":\"jage-memory-1\",\"backend\":\"metal\",\"quality_tier\":\"medium\",\"width\":1280,\"height\":720,\"frames\":600,"
        "\"heap_bytes\":" + std::to_string(heap_c) + ",\"heap_source\":\"malloc_zone_statistics\","
        "\"committed_bytes\":" + std::to_string(comm_c) + ","
        "\"device_bytes\":" + std::to_string(dev_c) + ",\"device_source\":\"MTLDevice.currentAllocatedSize\","
        "\"engine_owned_bytes\":" + std::to_string(heap_c + comm_c + dev_c) + ",\"footprint_bytes\":" + std::to_string(200 * kMiB) + ","
        "\"budget_bytes\":" + std::to_string(pl::memory_budget("medium", 1280, 720).total) + ","
        "\"rows\":[{\"name\":\"ecs-chunks\",\"subsystem\":\"ecs\",\"kind\":\"committed\",\"bytes\":" + std::to_string(comm_c) +
        ",\"count\":1,\"deferred\":false,\"transient_reserved\":0,\"rule\":\"committed pages of live ECS chunk slabs (mapped path)\"}]}\n";
    JAGE_CHECK(p::write_text(committed_over, committed_json));
    {
        const p::ProcessResult r = run_jage({"memory", "--report", committed_over, "--check"});
        JAGE_CHECK(r.exit_code == 1);
        JAGE_CHECK(r.stdout_text.find("170.00 MiB") != std::string::npos);
        const std::size_t top_pos = r.stdout_text.find("top owners:");
        JAGE_CHECK(top_pos != std::string::npos && r.stdout_text.substr(top_pos).find("ecs-chunks") != std::string::npos);
    }
}

JAGE_TEST(memory_cli, recording_named_loads_is_optional_and_checks_the_file_before_play) {
    p::ScopedTempDir tmp("record-loads");
    const auto project = tmp.child("project"), file = tmp.child("loads.json");
    std::string error, text;
    JAGE_CHECK(jage::scene::Project::create(project, "NamedLoads", error));
    const auto played = run_jage({"play", project, "--headless", "--frames", "1", "--fixed-hz", "30", "--record-loads", file});
    JAGE_CHECK(played.exit_code == 0 && p::read_text(file, text) && text.find("[]") != std::string::npos);
    const auto bad = run_jage({"play", project, "--headless", "--frames", "1", "--record-loads", project});
    JAGE_CHECK(bad.exit_code == 2 && bad.stdout_text.contains("--record-loads"));
}

JAGE_TEST(memory_cli, play_and_serve_write_memory_report_and_refuse_a_folder_as_its_file_before_a_frame) {
    JAGE_CHECK(!jage_exe().empty());
    p::ScopedTempDir tmp("memory-play");
    const std::string proj = tmp.child("proj");
    std::string error;
    JAGE_CHECK(jage::scene::Project::create(proj, "MemoryCliProj", error));

    const std::string serve_out = tmp.child("serve-memory.json");
    const p::ProcessResult serve_res = run_jage({"serve", proj, "--frames", "2", "--fixed-hz", "30", "--memory", serve_out});
    JAGE_CHECK(serve_res.exit_code == 0 && p::exists(serve_out));
    const p::ProcessResult print_res = run_jage({"memory", "--report", serve_out});
    JAGE_CHECK(print_res.exit_code == 0 && print_res.stdout_text.find("jage-memory-1") != std::string::npos);
    const p::ProcessResult check_res = run_jage({"memory", "--report", serve_out, "--check"});
    JAGE_CHECK(check_res.exit_code == 2);

    // A --memory target that is a folder is refused before the first frame, as every output path (manual 26, "Photos and recordings").
    const std::string bad_target = tmp.child("is-a-dir");
    JAGE_CHECK(p::create_directories(bad_target));
    const p::ProcessResult fail_res = run_jage({"play", proj, "--headless", "--frames", "1", "--fixed-hz", "30", "--memory", bad_target});
    JAGE_CHECK(fail_res.exit_code == 2);
    JAGE_CHECK(fail_res.stdout_text.find("--memory " + bad_target + ": path is a folder, not a file") != std::string::npos && fail_res.stdout_text.find("played ") == std::string::npos);
}

JAGE_TEST(memory_cli, host_gpu_memory_counts_only_its_own_device_with_another_device_live) {
    namespace r = jage::rhi;
    std::string no_native;
    if (p::get_env("JAGE_RHI_NO_NATIVE_DEVICE", no_native) && no_native == "1") return;
    r::DeviceDesc dd;
    dd.name = "extra-process-device";
    std::unique_ptr<r::Device> extra = r::create_device(dd);
    if (extra == nullptr || extra->capabilities().backend == r::Backend::Null) return;

    constexpr std::uint64_t k32MiB = 32ull << 20;
    r::TextureDesc td;
    td.width = 4096;
    td.height = 2048;
    td.format = r::Format::RGBA8Unorm;
    td.usage = r::TextureUsage::Sampled | r::TextureUsage::CopyDest;
    td.name = "other-device-32m";
    const r::TextureHandle tex = extra->create_texture(td);
    JAGE_CHECK(tex.valid());

    p::ScopedTempDir tmp("memory-host-two-devices");
    const std::string proj = tmp.child("proj");
    std::string error;
    JAGE_CHECK(jage::scene::Project::create(proj, "MemoryHostProj", error));

    pl::Options opts;
    opts.project = proj;
    opts.development = true;
    opts.window = false;
    opts.high_dpi = false;
    opts.width = 64;
    opts.height = 64;
    opts.frames = 2;
    opts.fixed_hz = 30;
    pl::Report report;
    const int rc = pl::run(opts, &report);
    JAGE_CHECK(rc == 0);

    std::uint64_t other_row_bytes = 0, all_live_device_rows = 0;
    for (const jage::core::MemoryRow& row : report.memory.rows) {
        if (row.kind != jage::core::MemoryKind::Device || row.deferred || row.name == "device (not named)") continue;
        all_live_device_rows += row.bytes;
        if (row.name == "other-device-32m") other_row_bytes += row.bytes;
    }
    JAGE_CHECK(other_row_bytes >= k32MiB);
    JAGE_CHECK(report.gpu_memory_bytes + other_row_bytes <= all_live_device_rows);
    if (extra->capabilities().backend == r::Backend::Metal)
        JAGE_CHECK(report.memory.device_source == "MTLDevice.currentAllocatedSize");

    extra->wait_idle();
    extra->destroy(tex);
}

JAGE_TEST(memory_cli, ecs_chunk_pages_count_into_engine_owned_on_the_mapped_path) {
    const auto find_chunks = [](const jage::core::MemoryReport& r) -> const jage::core::MemoryRow* {
        for (const jage::core::MemoryRow& row : r.rows)
            if (row.name == "ecs-chunks") return &row;
        return nullptr;
    };
    const jage::core::MemoryReport before = jage::core::memory_report();
    const jage::core::MemoryRow* before_row = find_chunks(before);
    JAGE_CHECK(before_row != nullptr && before_row->kind == jage::core::MemoryKind::Committed);
    const std::uint64_t base_bytes = before_row != nullptr ? before_row->bytes : 0;
    {
        jage::ecs::World world;
        for (int i = 0; i < 64; ++i) JAGE_CHECK(world.create() != jage::ecs::kNullEntity);
        const jage::core::MemoryReport during = jage::core::memory_report();
        const jage::core::MemoryTotals totals = jage::core::memory_totals();
        const jage::core::MemoryRow* during_row = find_chunks(during);
        JAGE_CHECK(during_row != nullptr && during_row->kind == jage::core::MemoryKind::Committed);
        JAGE_CHECK(during_row != nullptr && during_row->bytes >= base_bytes + jage::ecs::kChunkSize);
        JAGE_CHECK(during.committed >= base_bytes + jage::ecs::kChunkSize);
        JAGE_CHECK(during.engine_owned() == during.heap_in_use + during.committed + during.device_allocated);
        JAGE_CHECK(totals.committed >= base_bytes + jage::ecs::kChunkSize);
        JAGE_CHECK(totals.engine_owned() == totals.heap_in_use + totals.committed + totals.device_allocated);
    }
    const jage::core::MemoryReport after = jage::core::memory_report();
    const jage::core::MemoryRow* after_row = find_chunks(after);
    JAGE_CHECK(after_row != nullptr && after_row->bytes == base_bytes);
}

JAGE_TEST(memory_cli, driver_floor_probe_report_records_phase1_and_phase2_floor_bytes) {
    p::ScopedTempDir tmp("driver-floor-report");
    const std::string report_path = tmp.child("rhi-report.json");
    const p::ProcessResult res = run_jage({"test-scene", "--headless", "--subsystem", "rhi", "--report", report_path});
    JAGE_CHECK(res.exit_code == 0);
    std::string text;
    JAGE_CHECK(p::read_text(report_path, text));
    Value doc;
    jage::core::json::ParseError pe;
    JAGE_CHECK(jage::core::json::parse(text, doc, pe));
    const Value* probes = doc.find("probes");
    JAGE_CHECK(probes != nullptr && probes->type() == jage::core::json::Type::Array);
    if (probes == nullptr || probes->type() != jage::core::json::Type::Array) return;
    const Value* floor_probe = nullptr;
    for (const Value& entry : probes->as_array()) {
        const Value* sub = entry.find("subsystem");
        const Value* name = entry.find("name");
        if (sub != nullptr && name != nullptr && sub->type() == jage::core::json::Type::String && name->type() == jage::core::json::Type::String &&
            sub->as_string() == "rhi" && name->as_string() == "driver-floor") {
            floor_probe = &entry;
            break;
        }
    }
    JAGE_CHECK(floor_probe != nullptr);
    if (floor_probe == nullptr) return;
    const Value* ok = floor_probe->find("ok");
    const Value* detail = floor_probe->find("detail");
    JAGE_CHECK(detail != nullptr && detail->type() == jage::core::json::Type::Object);
    if (detail == nullptr || detail->type() != jage::core::json::Type::Object) return;
    bool is_null = false;
    const bool valid = validate_driver_floor_detail(*detail, is_null);
    JAGE_CHECK(ok != nullptr && ok->type() == jage::core::json::Type::Bool && ok->as_bool() != is_null && (floor_probe->find("not_drawn") != nullptr) == is_null);
    if (is_null) {
        (void)jage::test::require_graphics_device(false, "driver-floor probe detail");
        return;
    }
    JAGE_CHECK(valid);
}

JAGE_TEST(memory_cli, driver_floor_detail_validator_covers_every_backend_branch_and_rejects_mismatches) {
    bool is_null = false;
    // Vulkan software (lavapipe) and hardware branches.
    const Value vk_sw = make_synthetic_floor_detail("vulkan", 1, 1, "software_host_memory", 0, "software_host_memory_device", 0, 0, "software_host_memory_device", 0);
    JAGE_CHECK(validate_driver_floor_detail(vk_sw, is_null) && !is_null);
    JAGE_CHECK(!validate_driver_floor_detail(make_synthetic_floor_detail("vulkan", 1, 1, "software_host_memory", 0, "software_host_memory_device", 1, 0, "software_host_memory_device", 0), is_null));
    JAGE_CHECK(!validate_driver_floor_detail(make_synthetic_floor_detail("vulkan", 1, 1, "separate_device_memory", 0, "footprint_excludes_device_memory", 0, 0, "footprint_excludes_device_memory", 0), is_null));
    const Value vk_hw = make_synthetic_floor_detail("vulkan", 0, 0, "separate_device_memory", 0, "footprint_excludes_device_memory", 0, 0, "footprint_excludes_device_memory", 0);
    JAGE_CHECK(validate_driver_floor_detail(vk_hw, is_null) && !is_null);
    JAGE_CHECK(!validate_driver_floor_detail(make_synthetic_floor_detail("vulkan", 0, 0, "separate_device_memory", 0, "footprint_excludes_device_memory", 0, 1, "measured", 1024), is_null));

    const Value web_hw = make_synthetic_floor_detail("webgpu", 0, 0, "separate_device_memory", 0, "footprint_excludes_device_memory", 0, 0, "footprint_excludes_device_memory", 0);
    JAGE_CHECK(validate_driver_floor_detail(web_hw, is_null) && !is_null);
    const Value web_sw = make_synthetic_floor_detail("webgpu", 1, 0, "software_host_memory", 0, "software_host_memory_device", 0, 0, "software_host_memory_device", 0);
    JAGE_CHECK(validate_driver_floor_detail(web_sw, is_null) && !is_null);
    JAGE_CHECK(!validate_driver_floor_detail(make_synthetic_floor_detail("webgpu", 0, 0, "unified_footprint", 1, "measured", 1024, 1, "measured", 2048), is_null));

    // D3D12 hardware and software (WARP) branches.
    const Value d3d_hw = make_synthetic_floor_detail("d3d12", 0, 0, "separate_device_memory", 0, "footprint_excludes_device_memory", 0, 0, "footprint_excludes_device_memory", 0);
    JAGE_CHECK(validate_driver_floor_detail(d3d_hw, is_null) && !is_null);
    JAGE_CHECK(!validate_driver_floor_detail(make_synthetic_floor_detail("d3d12", 0, 0, "separate_device_memory", 0, "footprint_excludes_device_memory", 100, 0, "footprint_excludes_device_memory", 0), is_null));
    const Value d3d_sw = make_synthetic_floor_detail("d3d12", 1, 1, "software_host_memory", 0, "software_host_memory_device", 0, 0, "software_host_memory_device", 0);
    JAGE_CHECK(validate_driver_floor_detail(d3d_sw, is_null) && !is_null);

    // Metal unified hardware (rejecting phase-1 underflow) and Metal software branches.
    const Value mtl_hw = make_synthetic_floor_detail("metal", 0, 1, "unified_footprint", 1, "measured", 92'300'424, 1, "measured", 155'516'144);
    JAGE_CHECK(validate_driver_floor_detail(mtl_hw, is_null) && !is_null);
    JAGE_CHECK(!validate_driver_floor_detail(make_synthetic_floor_detail("metal", 0, 1, "unified_footprint", 0, "footprint_below_engine_owned", 0, 1, "measured", 155'516'144), is_null));
    const Value mtl_sw = make_synthetic_floor_detail("metal", 1, 0, "software_host_memory", 0, "software_host_memory_device", 0, 0, "software_host_memory_device", 0);
    JAGE_CHECK(validate_driver_floor_detail(mtl_sw, is_null) && !is_null);
#if defined(__APPLE__) && defined(__aarch64__)
    JAGE_CHECK(!validate_driver_floor_detail(make_synthetic_floor_detail("metal", 0, 0, "separate_device_memory", 0, "footprint_excludes_device_memory", 0, 0, "footprint_excludes_device_memory", 0), is_null));
#endif

    // Null exits cleanly before software/unified fields; unknown backend names fail.
    jage::core::json::Object null_obj;
    null_obj.emplace_back("backend", Value(std::string("null")));
    JAGE_CHECK(validate_driver_floor_detail(Value(std::move(null_obj)), is_null) && is_null);
    JAGE_CHECK(!validate_driver_floor_detail(make_synthetic_floor_detail("bogus-gpu", 0, 0, "separate_device_memory", 0, "footprint_excludes_device_memory", 0, 0, "footprint_excludes_device_memory", 0), is_null));

    // Invalid software/unified flags, zero counters, and wrong encoder counts are rejected.
    JAGE_CHECK(!validate_driver_floor_detail(make_synthetic_floor_detail("vulkan", 2, 1, "software_host_memory", 0, "software_host_memory_device", 0, 0, "software_host_memory_device", 0), is_null));
    JAGE_CHECK(!validate_driver_floor_detail(make_synthetic_floor_detail("vulkan", 1, 2, "software_host_memory", 0, "software_host_memory_device", 0, 0, "software_host_memory_device", 0), is_null));
    Value bad_enc = make_synthetic_floor_detail("vulkan", 1, 1, "software_host_memory", 0, "software_host_memory_device", 0, 0, "software_host_memory_device", 0);
    for (auto& [k, v] : bad_enc.as_object()) if (k == "phase1_blit_encoders") v = Value(std::int64_t{1});
    JAGE_CHECK(!validate_driver_floor_detail(bad_enc, is_null));
    Value bad_heap = make_synthetic_floor_detail("vulkan", 1, 1, "software_host_memory", 0, "software_host_memory_device", 0, 0, "software_host_memory_device", 0);
    for (auto& [k, v] : bad_heap.as_object()) if (k == "phase1_heap_bytes") v = Value(std::int64_t{0});
    JAGE_CHECK(!validate_driver_floor_detail(bad_heap, is_null));

    // Backend::External bracketed with register_external_backend / unregister_external_backend.
    {
        jage::rhi::register_external_backend(jage::rhi::ExternalBackendDesc{"fixture", &synthetic_external_factory, false});
        struct Unregister { ~Unregister() { jage::rhi::unregister_external_backend(); } } unregister;
        JAGE_CHECK(validate_driver_floor_detail(make_synthetic_floor_detail("fixture", 0, 1, "unified_footprint", 1, "measured", 8'388'608, 1, "measured", 16'777'216), is_null) && !is_null);
        JAGE_CHECK(validate_driver_floor_detail(make_synthetic_floor_detail("fixture", 0, 0, "separate_device_memory", 0, "footprint_excludes_device_memory", 0, 0, "footprint_excludes_device_memory", 0), is_null) && !is_null);
        JAGE_CHECK(validate_driver_floor_detail(make_synthetic_floor_detail("fixture", 1, 1, "software_host_memory", 0, "software_host_memory_device", 0, 0, "software_host_memory_device", 0), is_null) && !is_null);
        JAGE_CHECK(!validate_driver_floor_detail(make_synthetic_floor_detail("fixture", 0, 0, "none", 0, "no_device", 0, 0, "no_device", 0), is_null));
        JAGE_CHECK(!validate_driver_floor_detail(make_synthetic_floor_detail("fixture", 0, 1, "unified_footprint", 1, "measured", 0, 1, "measured", 16'777'216), is_null));
    }
    JAGE_CHECK(!validate_driver_floor_detail(make_synthetic_floor_detail("fixture", 0, 1, "unified_footprint", 1, "measured", 8'388'608, 1, "measured", 16'777'216), is_null));
}

JAGE_TEST(memory_cli, jage_memory_1_device_memory_model_write_optional_read_and_invalid_refusal) {
    JAGE_CHECK(!jage_exe().empty());
    p::ScopedTempDir tmp("memory-cli-model");

    // Newly written jage-memory-1 JSON carries a valid device_memory_model string.
    {
        const p::ProcessResult js = run_jage({"memory", "--json"});
        Value root;
        jage::core::json::ParseError perr;
        JAGE_CHECK(js.exit_code == 0 && jage::core::json::parse(js.stdout_text, root, perr));
        const Value* dm = root.find("device_memory_model");
        jage::core::DeviceMemoryModel parsed = jage::core::DeviceMemoryModel::None;
        JAGE_CHECK(dm != nullptr && dm->type() == jage::core::json::Type::String && jage::core::device_memory_model_from_name(dm->as_string(), parsed));
    }

    // Older jage-memory-1 JSON omitting device_memory_model loads and passes --check.
    const std::string legacy_json = make_report_json("metal", "medium", 1280, 720, 600, 40 * kMiB, "malloc_zone_statistics", 100 * kMiB, "MTLDevice.currentAllocatedSize");
    const std::string legacy_file = tmp.child("legacy.json");
    JAGE_CHECK(p::write_text(legacy_file, legacy_json));
    JAGE_CHECK(run_jage({"memory", "--report", legacy_file, "--check"}).exit_code == 0);

    // Valid device_memory_model loads cleanly; unknown string and wrong JSON type are refused.
    const auto with_model = [&](std::string_view raw_value) {
        const std::size_t pos = legacy_json.find("\"rows\"");
        return legacy_json.substr(0, pos) + "\"device_memory_model\":" + std::string(raw_value) + "," + legacy_json.substr(pos);
    };
    const std::string valid_file = tmp.child("valid-model.json");
    JAGE_CHECK(p::write_text(valid_file, with_model("\"software_host_memory\"")));
    JAGE_CHECK(run_jage({"memory", "--report", valid_file, "--check"}).exit_code == 0);

    const std::string bad_str_file = tmp.child("bad-model-str.json");
    JAGE_CHECK(p::write_text(bad_str_file, with_model("\"bogus\"")));
    JAGE_CHECK(run_jage({"memory", "--report", bad_str_file}).exit_code != 0);

    const std::string bad_type_file = tmp.child("bad-model-type.json");
    JAGE_CHECK(p::write_text(bad_type_file, with_model("42")));
    JAGE_CHECK(run_jage({"memory", "--report", bad_type_file}).exit_code != 0);
}

// The suite on a machine without a graphics driver, as the night's sanitizer lanes run it: every case skips or passes, none fails.
JAGE_TEST(memory_cli, every_case_skips_on_a_machine_without_a_graphics_driver) {
    std::string hidden;
    if (p::get_env("JAGE_RHI_NO_NATIVE_DEVICE", hidden) && hidden == "1") return;
    if (!p::has(p::Capability::ProcessLaunch)) {
        const p::CapabilityInfo info = p::capability(p::Capability::ProcessLaunch);
        std::printf("    process launch unavailable (%.*s): skipped\n", static_cast<int>(info.reason.size()), info.reason.data());
        return;
    }
    const std::string_view args[] = {"memory_cli"};
    const std::pair<std::string, std::string> env[] = {{"JAGE_RHI_NO_NATIVE_DEVICE", "1"}};
    p::ProcessResult res;
    if (!p::run_process(p::ProgramClass::Engine, p::executable_path(), args, res, {}, env)) {
        jage::test::check(false, "the suite's child run without a driver could not start: " + p::executable_path());
        return;
    }
    if (res.exit_code != 0) {
        std::size_t at = 0;
        while ((at = res.stdout_text.find("FAIL ", at)) != std::string::npos) {
            const std::size_t end = res.stdout_text.find('\n', at);
            std::printf("    without a driver: %s\n", res.stdout_text.substr(at, end - at).c_str());
            at = end;
        }
    }
    JAGE_CHECK(res.exit_code == 0);
}

JAGE_TEST(memory_cli_no_launch_child, run) {
    std::string flag;
    if (!p::get_env("JAGE_TEST_NO_PROCESS_LAUNCH", flag) || flag != "1") return;
    const p::Adapter no_launch{
        p::AdapterInfo{p::PlatformId::External, "NoLaunch", "no-launch", "", true, false, 1.0f},
        [](p::Capability c) -> p::CapabilityInfo {
            if (c == p::Capability::ProcessLaunch) return {false, "test", "the platform cannot start processes"};
            return {false, "test", "unavailable"};
        },
        p::WriteBudget{},
    };
    p::register_adapter(no_launch);
    jage_test_memory_cli_every_case_skips_on_a_machine_without_a_graphics_driver();
}

// On a platform without Capability::ProcessLaunch, every_case_skips skips cleanly without spawning a child process.
JAGE_TEST(memory_cli, every_case_skips_skips_when_platform_cannot_start_processes) {
    std::string hidden;
    if (p::get_env("JAGE_RHI_NO_NATIVE_DEVICE", hidden) && hidden == "1") return;
    if (!p::has(p::Capability::ProcessLaunch)) return;
    const std::string_view args[] = {"memory_cli_no_launch_child"};
    const std::pair<std::string, std::string> env[] = {{"JAGE_TEST_NO_PROCESS_LAUNCH", "1"}};
    p::ProcessResult res;
    JAGE_CHECK(p::run_process(p::ProgramClass::Engine, p::executable_path(), args, res, {}, env));
    JAGE_CHECK(res.exit_code == 0 && res.stdout_text.find("process launch unavailable (the platform cannot start processes): skipped") != std::string::npos);
}

JAGE_TEST(memory_cli, zones_report_includes_player_memory_report_zone) {
    if (!jage::test::require_native_backend("the offscreen player run of the zone table")) return;
    p::ScopedTempDir tmp("memory-zones");
    const std::string proj = tmp.child("proj");
    std::string error;
    JAGE_CHECK(jage::scene::Project::create(proj, "MemoryZonesProj", error));
    const std::string zones_path = tmp.child("zones.json");

    pl::Options opts;
    opts.project = proj;
    opts.development = true;
    opts.window = false;
    opts.high_dpi = false;
    opts.width = 64;
    opts.height = 64;
    opts.frames = 36;
    opts.fixed_hz = 30;
    opts.zones = zones_path;
    for (int i = 0; i < 40; ++i) jage::core::mark_frame();
    pl::Report report;
    JAGE_CHECK(pl::run(opts, &report) == 0);

    std::string text;
    JAGE_CHECK(p::read_text(zones_path, text));
    Value doc;
    jage::core::json::ParseError pe;
    JAGE_CHECK(jage::core::json::parse(text, doc, pe));
    const Value* zones = doc.find("zones");
    const Value* complete = doc.find("complete");
    const Value* frames = doc.find("frames");
    JAGE_CHECK(complete != nullptr && complete->as_bool());
    JAGE_CHECK(frames != nullptr && frames->as_double() == 7);
    JAGE_CHECK(zones != nullptr && zones->type() == jage::core::json::Type::Array);
    if (zones == nullptr || zones->type() != jage::core::json::Type::Array) return;
    bool found = false, counted = false;
    for (const Value& z : zones->as_array()) {
        const Value* path = z.find("path");
        const Value* calls = z.find("calls_per_frame");
        if (path != nullptr && path->as_string() == "player.frame")
            counted = calls != nullptr && std::abs(calls->as_double() * 7 - 6) < 0.0001;
        if (path != nullptr && path->type() == jage::core::json::Type::String && path->as_string() == "player.memory_report") {
            found = calls != nullptr && calls->is_number() && calls->as_double() > 0.0;
        }
    }
    JAGE_CHECK(found && counted);
}

JAGE_TEST(memory_cli, dynamic_gi_budget_adder_and_memory_report_fields_are_enforced) {
    JAGE_CHECK(pl::clipmap_budget_bytes("low") == 14 * kMiB);
    JAGE_CHECK(pl::clipmap_budget_bytes("medium") == 68 * kMiB);
    JAGE_CHECK(pl::clipmap_budget_bytes("high") == 96 * kMiB);
    JAGE_CHECK(pl::clipmap_budget_bytes("ultra") == 0);
    for (const std::string_view tier : {"low", "medium", "high"}) {
        const pl::MemoryBudget base = pl::memory_budget(tier, 1280, 720, false);
        const pl::MemoryBudget gi = pl::memory_budget(tier, 1280, 720, true);
        JAGE_CHECK(base.clipmap_adder == 0 && gi.clipmap_adder == pl::clipmap_budget_bytes(tier));
        JAGE_CHECK(gi.fixed == base.fixed && gi.per_pixel == base.per_pixel);
        JAGE_CHECK(gi.total == base.total + pl::clipmap_budget_bytes(tier));
    }

    // jage memory --json carries dynamic_gi and clipmap_bytes.
    {
        const p::ProcessResult js = run_jage({"memory", "--json"});
        Value root;
        jage::core::json::ParseError perr;
        JAGE_CHECK(js.exit_code == 0 && jage::core::json::parse(js.stdout_text, root, perr));
        const Value* dg = root.find("dynamic_gi");
        const Value* cb = root.find("clipmap_bytes");
        JAGE_CHECK(dg != nullptr && dg->type() == jage::core::json::Type::Bool && !dg->as_bool());
        JAGE_CHECK(cb != nullptr && cb->type() == jage::core::json::Type::Int && cb->as_int() == 0);
    }

    // Strict --check enforces base budget when dynamic_gi == false and adds clipmap_budget_bytes when dynamic_gi == true.
    p::ScopedTempDir tmp("memory-gi-check");
    const std::uint64_t base_med = pl::memory_budget("medium", 1280, 720, false).total;
    const std::uint64_t gi_med = pl::memory_budget("medium", 1280, 720, true).total;
    const std::uint64_t mid_owned = base_med + 48 * kMiB;
    JAGE_CHECK(mid_owned > base_med && mid_owned < gi_med);

    const std::string no_gi_file = tmp.child("no-gi.json");
    const std::string gi_pass_file = tmp.child("gi-pass.json");
    const std::string gi_over_file = tmp.child("gi-over.json");
    JAGE_CHECK(p::write_text(no_gi_file, make_report_json("metal", "medium", 1280, 720, 600, 40 * kMiB, "malloc_zone_statistics", mid_owned - 40 * kMiB, "MTLDevice.currentAllocatedSize", 2, {}, false, 0)));
    JAGE_CHECK(p::write_text(gi_pass_file, make_report_json("metal", "medium", 1280, 720, 600, 40 * kMiB, "malloc_zone_statistics", mid_owned - 40 * kMiB, "MTLDevice.currentAllocatedSize", 2, {}, true, 44 * kMiB)));
    JAGE_CHECK(p::write_text(gi_over_file, make_report_json("metal", "medium", 1280, 720, 600, 40 * kMiB, "malloc_zone_statistics", gi_med + 1 - 40 * kMiB, "MTLDevice.currentAllocatedSize", 2, {}, true, 44 * kMiB)));

    const p::ProcessResult r_no_gi = run_jage({"memory", "--report", no_gi_file, "--check"});
    const p::ProcessResult r_gi_pass = run_jage({"memory", "--report", gi_pass_file, "--check"});
    const p::ProcessResult r_gi_over = run_jage({"memory", "--report", gi_over_file, "--check"});
    JAGE_CHECK(r_no_gi.exit_code == 1 && r_no_gi.stdout_text.find("FAIL:") != std::string::npos);
    JAGE_CHECK(r_gi_pass.exit_code == 0 && r_gi_pass.stdout_text.find("+ 68 MiB GI") != std::string::npos);
    JAGE_CHECK(r_gi_over.exit_code == 1 && r_gi_over.stdout_text.find("+ 68 MiB GI") != std::string::npos);
    const std::uint64_t base_low = pl::memory_budget("low", 1280, 720, false).total;
    const std::uint64_t gi_low = pl::memory_budget("low", 1280, 720, true).total;
    const std::string gi_low_file = tmp.child("gi-low.json");
    JAGE_CHECK(p::write_text(gi_low_file, make_report_json("metal", "low", 1280, 720, 600, 40 * kMiB, "malloc_zone_statistics", base_low + 13 * kMiB - 40 * kMiB, "MTLDevice.currentAllocatedSize", 2, {}, true, 10 * kMiB)));
    const p::ProcessResult r_gi_low = run_jage({"memory", "--report", gi_low_file, "--check"});
    JAGE_CHECK(base_low + 13 * kMiB < gi_low && r_gi_low.exit_code == 0 && r_gi_low.stdout_text.find("+ 14 MiB GI") != std::string::npos);

    // Offscreen run of a non-GI scene writes dynamic_gi: false and clipmap_bytes: 0.
    if (!jage::test::require_native_backend("the offscreen player run of the memory report")) return;
    const std::string proj = tmp.child("proj");
    std::string error;
    JAGE_CHECK(jage::scene::Project::create(proj, "MemoryNoGiProj", error));
    const std::string rep_path = tmp.child("run-mem.json");
    pl::Options opts;
    opts.project = proj;
    opts.development = true;
    opts.window = false;
    opts.high_dpi = false;
    opts.width = 64;
    opts.height = 64;
    opts.frames = 2;
    opts.fixed_hz = 60;
    opts.memory_report = rep_path;
    pl::Report rep;
    JAGE_CHECK(pl::run(opts, &rep) == 0);
    JAGE_CHECK(!rep.dynamic_gi && rep.clipmap_bytes == 0);
    std::string text;
    Value doc;
    jage::core::json::ParseError pe;
    JAGE_CHECK(p::read_text(rep_path, text) && jage::core::json::parse(text, doc, pe));
    JAGE_CHECK(doc.find("dynamic_gi") != nullptr && !doc.find("dynamic_gi")->as_bool());
    JAGE_CHECK(doc.find("clipmap_bytes") != nullptr && doc.find("clipmap_bytes")->as_int() == 0);

    // End-to-end Host run with Environment::dynamic_gi == true writes dynamic_gi, clipmap_bytes > 0, and GI budget_bytes.
    std::string no_native;
    if (!(p::get_env("JAGE_RHI_NO_NATIVE_DEVICE", no_native) && no_native == "1")) {
        jage::rhi::DeviceDesc dd;
        dd.name = "memory-gi-probe";
        std::unique_ptr<jage::rhi::Device> probe = jage::rhi::create_device(dd);
        const bool has_native = probe != nullptr && probe->capabilities().backend != jage::rhi::Backend::Null;
        probe.reset();
        if (has_native) {
            jage::scene::Document main_doc;
            std::vector<jage::scene::Issue> issues;
            JAGE_CHECK(main_doc.load(p::join(proj, "scenes/main"), issues));
            Value env_v, cam_v, xform_v;
            JAGE_CHECK(jage::core::json::parse(R"({"dynamic_gi": true})", env_v, pe));
            JAGE_CHECK(jage::core::json::parse(R"({"main": true})", cam_v, pe));
            JAGE_CHECK(jage::core::json::parse(R"({"position": [0.0, 2.0, -5.0], "rotation": [0.0, 0.0, 0.0, 1.0], "scale": [1.0, 1.0, 1.0]})", xform_v, pe));
            jage::scene::Entity& cam = main_doc.create("Camera", {});
            cam.components["Transform"] = std::move(xform_v);
            cam.components["Camera"] = std::move(cam_v);
            jage::scene::Entity& env = main_doc.create("Environment", {});
            env.components["Environment"] = std::move(env_v);
            JAGE_CHECK(main_doc.save(p::join(proj, "scenes/main"), issues));

            const std::string gi_rep_path = tmp.child("run-mem-gi.json");
            pl::Options gi_opts = opts;
            gi_opts.tier = "low";
            gi_opts.memory_report = gi_rep_path;
            pl::Report gi_rep;
            JAGE_CHECK(pl::run(gi_opts, &gi_rep) == 0);
            JAGE_CHECK(gi_rep.dynamic_gi && gi_rep.clipmap_bytes > 0);
            std::string gi_text;
            Value gi_doc;
            JAGE_CHECK(p::read_text(gi_rep_path, gi_text) && jage::core::json::parse(gi_text, gi_doc, pe));
            const Value* dg = gi_doc.find("dynamic_gi");
            const Value* cb = gi_doc.find("clipmap_bytes");
            const Value* bb = gi_doc.find("budget_bytes");
            const std::uint64_t expected_budget = pl::memory_budget("low", gi_opts.width, gi_opts.height, true).total;
            JAGE_CHECK(dg != nullptr && dg->type() == jage::core::json::Type::Bool && dg->as_bool());
            JAGE_CHECK(cb != nullptr && cb->type() == jage::core::json::Type::Int && static_cast<std::uint64_t>(cb->as_int()) == gi_rep.clipmap_bytes);
            JAGE_CHECK(bb != nullptr && bb->type() == jage::core::json::Type::Int && static_cast<std::uint64_t>(bb->as_int()) == expected_budget);
            // the footprint budget is the engine's plus the share the system holds for the process
            const Value* fb = gi_doc.find("footprint_budget_bytes");
            JAGE_CHECK(fb != nullptr && fb->type() == jage::core::json::Type::Int && static_cast<std::uint64_t>(fb->as_int()) == expected_budget + pl::kSystemShareBytes);
        }
    }
}

JAGE_TEST(memory_cli, the_player_accepts_each_load_detail_and_explains_a_bad_one) {
    p::ScopedTempDir tmp("load-detail");
    const auto project = tmp.child("project");
    std::string error;
    JAGE_CHECK(jage::scene::Project::create(project, "Loading", error));
    for (const auto* detail : {"whole", "coarse"}) {
        const auto played = run_jage({"play", project, "--headless", "--frames", "1", "--fixed-hz", "30", "--load-detail", detail});
        JAGE_CHECK(played.exit_code == 0);
    }
    const auto bad = run_jage({"play", project, "--headless", "--frames", "1", "--load-detail", "none"});
    JAGE_CHECK(bad.exit_code == 2 && bad.stdout_text.contains("coarse or whole"));
}
