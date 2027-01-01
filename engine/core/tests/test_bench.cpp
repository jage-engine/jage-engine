#include <algorithm>
#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <initializer_list>
#include <string>
#include <string_view>
#include <vector>

#include "jage/core/bench.hpp"
#include "jage/core/command.hpp"
#include "jage/core/version.hpp"
#include "jage/platform/application.hpp"
#include "jage/platform/file.hpp"
#include "jage/test/test.hpp"

namespace core = jage::core;
using core::json::Object;
using core::json::Value;

namespace {

// a stepped clock: the scene moves it, so every figure of the record is known
core::Nanoseconds g_ns = 0;
core::Nanoseconds stepped_clock() { return g_ns; }

// step k (from 1) lasts k ms, the load 5 ms; two passes, one only on even steps, both reported for the frame they belong to
core::BenchOutcome stepped(core::BenchSession& s, const void*, std::string&) {
    g_ns += 5'000'000;
    s.backend("test", "stand-in GPU", true, core::BenchSession::Surface::Offscreen);
    s.loaded();
    std::int64_t k = 0;
    while (s.begin_step()) {
        ++k;
        g_ns += k * 1'000'000;
        s.end_step();
        s.counter("draws", 61);
        s.gpu_pass(s.step(), "a", 2'000'000);
        if (k % 2 == 0) s.gpu_pass(s.step(), "b", static_cast<std::uint64_t>(k) * 100'000);
    }
    s.memory(1000);
    s.result("hash", "0x0000000000000001");
    s.fact("workers", Value(std::int64_t{1}));
    return core::BenchOutcome::Ran;
}

core::BenchOutcome unsupported(core::BenchSession&, const void*, std::string& error) {
    error = "feature unavailable on this target";
    return core::BenchOutcome::Unsupported;
}

core::BenchOutcome ends_early(core::BenchSession& s, const void*, std::string&) {
    for (int i = 0; i < 3 && s.begin_step(); ++i) s.end_step();
    return core::BenchOutcome::Ran;
}

core::BenchOutcome reports_inside(core::BenchSession& s, const void*, std::string&) {
    while (s.begin_step()) {
        s.counter("draws", 1);
        s.end_step();
    }
    return core::BenchOutcome::Ran;
}

constexpr std::string_view kTiers[] = {"high", "low"};
constexpr core::BenchParameter kParameters[] = {{"instances", "200", "props"}, {"layout", "scatter", "how they stand"}};

}  // namespace

JAGE_BENCH_SCENE({.name = "test/stepped", .subsystem = "core", .product = "engine", .summary = "a stepped clock", .steps = 10, .warmup = 2, .run = &stepped});
JAGE_BENCH_SCENE({.name = "test/a-product", .subsystem = "module", .product = "harbour", .summary = "a product's scene", .steps = 4, .warmup = 1, .width = 320, .height = 180,
                  .tiers = kTiers, .default_tier = "high", .parameters = kParameters, .run = &stepped});

namespace {

Value run(std::string_view scene, std::initializer_list<std::pair<std::string, std::string>> params = {}, std::string machine = "m1") {
    core::BenchOptions o;
    o.clock = &stepped_clock;
    o.cpu_zones = false;
    o.machine = std::move(machine);
    o.parameters.assign(params.begin(), params.end());
    g_ns = 0;
    Value record;
    std::string error;
    JAGE_CHECK(core::run_bench_scene(*core::find_bench_scene(scene), o, record, error) == core::BenchOutcome::Ran);
    JAGE_CHECK(error.empty());
    return record;
}

Value& at(Value& v, std::initializer_list<std::string_view> path) {
    Value* x = &v;
    for (const std::string_view p : path) x = const_cast<Value*>(x->find(p));
    return *x;
}

double num(const Value& v, std::initializer_list<std::string_view> path) {
    const Value* x = &v;
    for (const std::string_view p : path) {
        x = x->find(p);
        if (x == nullptr) return -1;
    }
    return x->as_double();
}

int code_of(std::initializer_list<std::string_view> args) {
    const std::vector<std::string_view> v(args);
    return core::run_command(*core::find_command("bench"), v);
}

}  // namespace

JAGE_TEST(bench, the_registry_is_sorted_and_finds_product_tiers_and_parameters) {
    const auto scenes = core::bench_scenes();
    for (std::size_t i = 1; i < scenes.size(); ++i) JAGE_CHECK(scenes[i - 1].name < scenes[i].name);
    const core::BenchScene* s = core::find_bench_scene("test/a-product");
    JAGE_CHECK(s != nullptr && s->product == "harbour" && s->tiers.size() == 2 && s->tiers[0] == "high" && s->default_tier == "high" && s->parameters.size() == 2 && s->width == 320);
    JAGE_CHECK(core::find_bench_scene("test/none") == nullptr);
    JAGE_CHECK(core::find_bench_scene("probe/stepped") == nullptr);
    // the platform layer installs the machine source in every host that links it
    JAGE_CHECK(!jage::platform::os_version().empty() && core::machine_source() != nullptr);
}

JAGE_TEST(bench, the_registry_scene_finds_every_entry_on_each_run) {
    const auto* scene = core::find_bench_scene("core/registry");
    JAGE_CHECK(scene && scene->steps == 200 && scene->warmup == 20);
    if (!scene) return;
    const auto before = core::registries();
    for (int i = 0; i < 2; ++i) {
        const Value record = run(scene->name);
        const Value* results = record.find("results");
        const Value* found = results ? results->find("found") : nullptr;
        JAGE_CHECK(found && found->as_string() == "1000");
        JAGE_CHECK(core::registries().size() == before.size());
    }
}

JAGE_TEST(bench, run_refuses_an_unknown_scene_parameter_tier_and_size_with_code_2) {
    JAGE_CHECK(code_of({"run", "test/none"}) == 2);
    JAGE_CHECK(code_of({"run", "test/a-product", "--param", "colour=red"}) == 2);
    JAGE_CHECK(code_of({"run", "test/a-product", "--tier", "ultra"}) == 2);
    JAGE_CHECK(code_of({"run", "test/stepped", "--tier", "high"}) == 2);
    JAGE_CHECK(code_of({"run", "test/stepped", "--size", "320x180"}) == 2);
    JAGE_CHECK(code_of({"run", "test/stepped", "--steps", "0"}) == 2);
    JAGE_CHECK(code_of({"frobnicate"}) == 2);
    JAGE_CHECK(code_of({"run", "test/stepped", "--machine", "Mac17,16"}) == 2);
    JAGE_CHECK(code_of({"run", "test/stepped", "--case", "Not/A-Name"}) == 2);
    core::BenchSetup setup;
    std::string error;
    core::BenchOptions o;
    o.parameters = {{"instances", "5000"}};
    o.tier = "low";
    JAGE_CHECK(core::make_bench_setup(*core::find_bench_scene("test/a-product"), o, setup, error));
    JAGE_CHECK(setup.tier == "low" && setup.parameters.size() == 2 && setup.parameters[0].second == "5000" && setup.parameters[1].second == "scatter");
    JAGE_CHECK(setup.width == 320 && setup.steps == 4 && setup.warmup == 1 && setup.case_name == "test/a-product");
}

JAGE_TEST(bench_record, percentiles_count_the_measured_steps_by_nearest_rank) {
    const Value r = run("test/stepped");
    // steps 1 and 2 (1 and 2 ms) warm up; the measured ones last 3 to 12 ms
    JAGE_CHECK(num(r, {"metrics", "frame_ms", "p50"}) == 7.0 && num(r, {"metrics", "frame_ms", "p95"}) == 12.0 && num(r, {"metrics", "frame_ms", "p99"}) == 12.0);
    JAGE_CHECK(num(r, {"metrics", "frame_ms", "max"}) == 12.0 && num(r, {"metrics", "frame_ms", "mean"}) == 7.5);
    JAGE_CHECK(num(r, {"run", "steps"}) == 10 && num(r, {"run", "warmup"}) == 2);
    JAGE_CHECK(num(r, {"metrics", "counters", "draws", "p50"}) == 61 && num(r, {"metrics", "counters", "draws", "last"}) == 61);
}

JAGE_TEST(bench_record, the_load_time_ends_at_loaded) {
    const Value r = run("test/stepped");
    JAGE_CHECK(num(r, {"metrics", "load_ms"}) == 5.0);
    JAGE_CHECK(r.find("metrics")->find("load_from")->as_string() == "scene");
}

JAGE_TEST(bench_record, a_gpu_time_lands_on_its_step_and_a_step_without_the_pass_counts_0) {
    const Value r = run("test/stepped");
    // pass a: 2 ms every step; pass b: k * 0.1 ms on even k only; measured k 3 to 12: frames 2, 2.4, 2, 2.6, ... 3.2
    JAGE_CHECK(num(r, {"metrics", "gpu_frame_ms", "max"}) == 3.2);
    JAGE_CHECK(num(r, {"metrics", "gpu_frame_ms", "p50"}) == 2.0);
    const Value& passes = *r.find("metrics")->find("gpu_passes");
    JAGE_CHECK(passes.as_array().size() == 2);
    JAGE_CHECK(passes.as_array()[1].find("name")->as_string() == "b" && passes.as_array()[1].find("frames")->as_int() == 5);
    JAGE_CHECK(passes.as_array()[1].find("p50_ms")->as_double() == 0.0 && passes.as_array()[0].find("p50_ms")->as_double() == 2.0);
}

JAGE_TEST(bench_record, two_runs_on_the_stepped_clock_give_the_same_bytes_and_only_schema_keys) {
    // what the process measures of itself (footprint, the session's bytes, the load, the machine's CPU) is not the clock's
    auto fixed = [](Value r) {
        at(r, {"conditions"}) = Value();
        at(r, {"metrics", "memory", "footprint_bytes"}) = Value();
        at(r, {"metrics", "memory", "footprint_peak_bytes"}) = Value();
        return core::json::write(r);
    };
    const Value a = run("test/stepped"), b = run("test/stepped");
    JAGE_CHECK(fixed(a) == fixed(b));
    std::string error;
    JAGE_CHECK(core::validate_bench_record(a, error));
    const std::string text = core::json::write(a);
    for (const std::string_view banned : {"\"time\"", "\"date\"", "\"host\"", "\"pid\"", "\"path\""}) JAGE_CHECK(text.find(banned) == std::string::npos);
    JAGE_CHECK(a.find("build")->find("type")->as_string() == core::build_type() && a.find("machine")->find("name")->as_string() == "m1");
}

JAGE_TEST(bench_record, an_early_end_a_protocol_error_and_unsupported_each_name_themselves) {
    const auto outcome = [](core::BenchFn fn, std::string& error) {
        const core::BenchScene s{.name = "test/x", .subsystem = "core", .product = "engine", .summary = "", .steps = 10, .warmup = 0, .run = fn};
        core::BenchOptions o;
        o.cpu_zones = false;
        Value record;
        error.clear();
        return core::run_bench_scene(s, o, record, error);
    };
    std::string error;
    JAGE_CHECK(outcome(&ends_early, error) == core::BenchOutcome::Failed && error == "test/x: the scene ended after 3 of 10 measured steps");
    JAGE_CHECK(outcome(&reports_inside, error) == core::BenchOutcome::Failed && error == "test/x: a report inside a step");
    JAGE_CHECK(outcome(&unsupported, error) == core::BenchOutcome::Unsupported && error == "test/x: feature unavailable on this target");
    static constexpr core::BenchParameter kBadParam[] = {{"instances", "0", ""}};
    const core::BenchScene bad_s{.name = "test/x", .subsystem = "core", .product = "engine", .summary = "", .steps = 10, .warmup = 0, .parameters = kBadParam,
                                 .run = [](core::BenchSession& s, const void*, std::string& err) {
                                     std::int64_t n = 0;
                                     if (!s.integer("instances", 1, 10, n, err)) return core::BenchOutcome::BadInput;
                                     return core::BenchOutcome::Ran;
                                 }};
    core::BenchOptions bo;
    bo.cpu_zones = false;
    Value rec;
    error.clear();
    JAGE_CHECK(core::run_bench_scene(bad_s, bo, rec, error) == core::BenchOutcome::BadInput && error == "test/x: instances is 1 to 10");
}

JAGE_TEST(bench_record, validate_refuses_another_format_a_missing_and_an_unknown_field) {
    std::string error;
    Value r = run("test/stepped");
    JAGE_CHECK(core::validate_bench_record(r, error));
    Value other = r;
    at(other, {"format"}) = Value("jage-bench");
    JAGE_CHECK(!core::validate_bench_record(other, error) && error == "not a jage-bench-record document (format jage-bench)");
    Value newer = r;
    at(newer, {"version"}) = Value(std::int64_t{2});
    at(newer, {"run"}).as_object().emplace_back("seed", Value("1"));
    JAGE_CHECK(!core::validate_bench_record(newer, error) && error == "jage-bench-record version 2, this binary reads version 1: use the jage of the file's commit");
    Value missing = r;
    auto& run_object = at(missing, {"run"}).as_object();
    run_object.erase(run_object.begin());
    JAGE_CHECK(!core::validate_bench_record(missing, error) && error == "run.steps is missing");
    Value unknown = r;
    at(unknown, {"machine"}).as_object().emplace_back("host", Value("box"));
    JAGE_CHECK(!core::validate_bench_record(unknown, error) && error == "unknown member machine.host");
}

namespace {
// an injected machine source: the CPU times of the first measured step and of the last step's end
core::CpuTimes g_cpu[2];
int g_cpu_calls = 0;
core::CpuTimes injected_cpu() noexcept { return g_cpu[std::min(g_cpu_calls++, 1)]; }
core::MachineFacts injected_facts() { return core::MachineFacts{"test-platform", "Model", "Processor", "Test OS", 4, 1024}; }
double foreign_with(core::CpuTimes before, core::CpuTimes after) {
    const core::MachineSource* installed = core::machine_source();
    const core::MachineSource source{&injected_facts, &injected_cpu, nullptr, nullptr, nullptr};
    g_cpu[0] = before;
    g_cpu[1] = after;
    g_cpu_calls = 0;
    core::set_machine_source(&source);
    const Value r = run("test/stepped");
    core::set_machine_source(installed);
    return num(r, {"conditions", "foreign_cpu"});
}
}  // namespace

JAGE_TEST(bench_record, the_foreign_share_is_minus_1_when_a_counter_stood_or_wrapped) {
    // 1000 ns of all cores, 600 busy, 200 of them this process: other processes used 40 %
    JAGE_CHECK(foreign_with({0, 100, 1000, true}, {200, 700, 2000, true}) == 0.4);
    JAGE_CHECK(foreign_with({0, 100, 1000, true}, {200, 700, 1000, true}) == -1);   // the total stood
    JAGE_CHECK(foreign_with({0, 100, 1000, true}, {200, 50, 2000, true}) == -1);    // the busy counter went back (32-bit ticks wrapped)
    JAGE_CHECK(foreign_with({0, 100, 1000, false}, {200, 700, 2000, false}) == -1);  // not known here
}

JAGE_TEST(bench_record, a_machine_source_without_a_footprint_writes_minus_1) {
    const core::MachineSource* installed = core::machine_source();
    const core::MachineSource source{&injected_facts, nullptr, nullptr, nullptr, nullptr};
    core::set_machine_source(&source);
    const Value r = run("test/stepped");
    core::set_machine_source(installed);
    JAGE_CHECK(num(r, {"metrics", "memory", "footprint_bytes"}) == -1 && num(r, {"metrics", "memory", "footprint_peak_bytes"}) == -1);
    JAGE_CHECK(num(r, {"metrics", "memory", "device_bytes"}) == 1000 && num(r, {"conditions", "foreign_cpu"}) == -1);
    JAGE_CHECK(r.find("conditions")->find("thermal_before")->as_string() == "unknown");
}

JAGE_TEST(bench_record, a_host_that_marks_its_own_frames_gets_no_frame_from_the_session) {
    core::BenchSetup setup;
    setup.steps = 4;
    setup.cpu_zones = false;
    setup.mark_frames = false;
    core::BenchSession s(setup);
    const std::uint64_t before = core::current_frame();
    while (s.begin_step()) s.end_step();
    JAGE_CHECK(core::current_frame() == before);
    setup.mark_frames = true;
    core::BenchSession t(setup);
    while (t.begin_step()) t.end_step();
    JAGE_CHECK(core::current_frame() == before + 4);
}

JAGE_TEST(bench_record, a_host_that_marks_its_own_frames_sets_load_parameters_and_thermal_itself) {
    core::ProfilerConsumer consumer;
    core::reset();
    core::BenchSetup setup;
    setup.case_name = "host-case";
    setup.scene = "player/play";
    setup.subsystem = "player";
    setup.product = "engine";
    setup.machine = "m1";
    setup.steps = 20;
    setup.warmup = 2;
    setup.cpu_zones = true;
    setup.mark_frames = true;
    setup.clock = &stepped_clock;
    setup.parameters = {{"project", "/abs/path"}, {"input", "/abs/input.json"}};
    setup.thermal = []() noexcept { return core::ThermalState::Nominal; };
    g_ns = 0;
    core::BenchSession s(setup);
    s.set_mark_frames(false);
    s.set_thermal_source([]() noexcept { return core::ThermalState::Severe; });
    s.set_product("GameProd");
    s.omit_parameter("project");
    s.set_parameter("input", "ab");
    s.load_time(5'000'000, true);
    const std::uint64_t frame_before = core::current_frame();
    for (int i = 0; i < 22; ++i) {
        core::mark_frame();
        JAGE_CHECK(s.begin_step());
        g_ns += 1'000'000;
        s.end_step();
    }
    JAGE_CHECK(!s.begin_step());
    JAGE_CHECK(core::current_frame() == frame_before + 22);
    // at measured step 16 the session captured steps 1..15 (leaving out step 16); finish() flushes steps 16..20
    JAGE_CHECK(s.zones().frames() == 15);
    Value record;
    std::string error;
    JAGE_CHECK(s.finish(record, error) && error.empty());
    JAGE_CHECK(core::validate_bench_record(record, error) && error.empty());
    JAGE_CHECK(s.zones().frames() == 20);
    bool found_table = false;
    for (const core::ZoneRow& row : s.zones().rows()) {
        if (row.path == "bench.step") {
            found_table = true;
            JAGE_CHECK(row.calls_per_frame == 1.0);
        }
    }
    JAGE_CHECK(found_table);
    JAGE_CHECK(record.find("product")->as_string() == "GameProd");
    JAGE_CHECK(record.find("parameters")->find("project") == nullptr);
    JAGE_CHECK(record.find("parameters")->find("input")->as_string() == "ab");
    JAGE_CHECK(num(record, {"metrics", "load_ms"}) == 5.0);
    JAGE_CHECK(record.find("metrics")->find("load_from")->as_string() == "process");
    JAGE_CHECK(record.find("conditions")->find("thermal_before")->as_string() == "severe");
    JAGE_CHECK(record.find("conditions")->find("thermal_after")->as_string() == "severe");
    bool found_record = false;
    for (const Value& z : record.find("metrics")->find("cpu_zones")->as_array()) {
        if (z.find("path")->as_string() == "bench.step") {
            found_record = true;
            JAGE_CHECK(z.find("calls")->as_double() == 1.0);
        }
    }
    JAGE_CHECK(found_record);
}

// ---- comparison and baselines

namespace {

const char* const kGate = R"({"format": "jage-bench-gate", "version": 1, "runs": 3, "prime": 1,
 "valid": {"foreign_cpu_max": 0.10, "thermal_max": "light"},
 "calm": {"foreign_cpu_max": 0.05, "sample_ms": 1000, "hold_ms": 3000, "wait_s": 600},
 "stale": {"percent": 10, "spread_factor": 2},
 "rules": [{"metric": "result.*", "kind": "exact"}, {"metric": "counter.*.p50", "kind": "exact"},
           {"metric": "frame_ms.p99", "kind": "limit", "max": 100, "case": "limited"},
           {"metric": "frame_ms.p50", "kind": "timing", "percent": 5, "spread_factor": 2},
           {"metric": "memory.device_bytes", "kind": "size", "percent": 5, "spread_factor": 2}],
 "cases": [{"name": "c", "scene": "test/stepped"}, {"name": "limited", "scene": "test/stepped"}],
 "machines": {"m1": {"skip": []}}})";

Value gate() {
    Value g;
    core::json::ParseError pe;
    JAGE_CHECK(core::json::parse(kGate, g, pe));
    return g;
}

// every record of a test is a run of its own: its frame maximum is a serial number, so no two hold the same metrics
int g_serial = 0;

core::BenchFile record(double p50, std::string case_name = "c", std::string machine = "m1") {
    core::BenchFile f;
    ++g_serial;
    f.path = case_name + "-" + std::to_string(p50) + "-" + std::to_string(g_serial) + ".json";
    f.value = run("test/stepped", {}, std::move(machine));
    at(f.value, {"case"}) = Value(case_name);
    at(f.value, {"metrics", "frame_ms", "p50"}) = Value(p50);
    at(f.value, {"metrics", "frame_ms", "max"}) = Value(1000.0 + g_serial);
    at(f.value, {"conditions", "foreign_cpu"}) = Value(0.01);
    at(f.value, {"conditions", "timing_asserted"}) = Value(true);
    return f;
}

std::vector<core::BenchFile> records(std::initializer_list<double> p50s) {
    std::vector<core::BenchFile> out;
    for (const double x : p50s) out.push_back(record(x));
    return out;
}

// a baselines folder with case c on m1 from runs of 10.0, 10.2 and 10.4 ms
jage::test::TempDir baselines(std::string_view tag) {
    jage::test::TempDir dir(tag);
    const std::vector<core::BenchFile> base = records({10.0, 10.2, 10.4});
    const core::BenchVerdict v = core::write_bench_baselines(gate(), dir.path(), "GAME-1193", false, base);
    JAGE_CHECK(v.code == 0);
    return dir;
}

bool has_line(const core::BenchVerdict& v, std::string_view start) {
    for (const std::string& l : v.lines)
        if (l.starts_with(start)) return true;
    for (const std::string& l : v.lines) std::printf("    line: %s\n", l.c_str());
    return false;
}

std::string status(const core::BenchVerdict& v) { return v.verdict.find("cases")->as_array()[0].find("status")->as_string(); }

}  // namespace

JAGE_TEST(bench_compare, within_the_percent_and_within_the_spread_hold) {
    const jage::test::TempDir dir = baselines("bench-held");
    // 10.6 is under 5 % (10.71); 10.8 is over it but under twice the spread 0.4 (11.0)
    core::BenchVerdict v = core::compare_bench_records(gate(), dir.path(), "", records({10.6, 10.5, 11.9}), true);
    JAGE_CHECK(v.code == 0 && status(v) == "held");
    v = core::compare_bench_records(gate(), dir.path(), "", records({10.8, 10.8, 10.8}), true);
    JAGE_CHECK(v.code == 0 && status(v) == "held");
}

JAGE_TEST(bench_compare, a_regression_names_the_metric_both_values_and_the_threshold) {
    const jage::test::TempDir dir = baselines("bench-regression");
    const core::BenchVerdict v = core::compare_bench_records(gate(), dir.path(), "", records({11.2, 11.3, 11.1}), true);
    JAGE_CHECK(v.code == 1 && status(v) == "regression");
    JAGE_CHECK(has_line(v, "REGRESSION c frame_ms.p50: 11.2 against the baseline 10.2 (runs 10 to 10.4), threshold: worse by more than 5 % (10.71) and by more than 2 x the spread 0.4 (11)"));
}

JAGE_TEST(bench_compare, timing_not_asserted_reports_a_timing_finding_and_still_fails_a_size_one) {
    const jage::test::TempDir dir = baselines("bench-reported");
    core::BenchVerdict v = core::compare_bench_records(gate(), dir.path(), "", records({11.2, 11.3, 11.1}), false);
    JAGE_CHECK(v.code == 0 && has_line(v, "reported (JAGE_TIMING_ASSERT=0) c frame_ms.p50"));
    std::vector<core::BenchFile> heavier = records({10.2, 10.2, 10.2});
    for (core::BenchFile& f : heavier) at(f.value, {"metrics", "memory", "device_bytes"}) = Value(std::int64_t{2000});
    v = core::compare_bench_records(gate(), dir.path(), "", heavier, false);
    JAGE_CHECK(v.code == 1 && has_line(v, "REGRESSION c memory.device_bytes"));
}

JAGE_TEST(bench_compare, an_exact_result_that_differs_fails) {
    const jage::test::TempDir dir = baselines("bench-exact");
    std::vector<core::BenchFile> r = records({10.2, 10.2, 10.2});
    for (core::BenchFile& f : r) at(f.value, {"results", "hash"}) = Value("0x0000000000000002");
    const core::BenchVerdict v = core::compare_bench_records(gate(), dir.path(), "", r, true);
    JAGE_CHECK(v.code == 1 && has_line(v, "REGRESSION c result.hash: 0x0000000000000002 against the baseline 0x0000000000000001, threshold: equal"));
}

JAGE_TEST(bench_compare, a_machine_without_a_baseline_is_recorded_only) {
    const jage::test::TempDir dir = baselines("bench-recorded");
    std::vector<core::BenchFile> r;
    for (const double x : {50.0, 50.0, 50.0}) r.push_back(record(x, "c", "other-box"));
    const core::BenchVerdict v = core::compare_bench_records(gate(), dir.path(), "", r, true);
    JAGE_CHECK(v.code == 0 && status(v) == "recorded" && has_line(v, "no baseline for other-box: recorded only (c, 3 records)"));
}

JAGE_TEST(bench_compare, a_record_over_the_foreign_cpu_limit_is_dropped_and_the_case_is_not_measured) {
    const jage::test::TempDir dir = baselines("bench-busy");
    std::vector<core::BenchFile> r = records({10.2, 10.2, 10.2});
    at(r[1].value, {"conditions", "foreign_cpu"}) = Value(0.4);
    const core::BenchVerdict v = core::compare_bench_records(gate(), dir.path(), "", r, true);
    JAGE_CHECK(v.code == 3 && status(v) == "not_measured" && has_line(v, "dropped c-10.200000-"));
}

JAGE_TEST(bench_compare, other_settings_build_type_record_version_and_hardware_are_input_errors) {
    const jage::test::TempDir dir = baselines("bench-incomparable");
    const auto changed = [&](std::initializer_list<std::string_view> path, Value v) {
        std::vector<core::BenchFile> r = records({10.2, 10.2, 10.2});
        for (core::BenchFile& f : r) at(f.value, path) = v;
        return core::compare_bench_records(gate(), dir.path(), "", r, true);
    };
    core::BenchVerdict v = changed({"run", "steps"}, Value(std::int64_t{60}));
    JAGE_CHECK(v.code == 2 && has_line(v, "bench: c: the records ran with run "));
    const std::string other_type = core::build_type() == "Debug" ? "Release" : "Debug";
    v = changed({"build", "type"}, Value(other_type));
    JAGE_CHECK(v.code == 2 && has_line(v, "bench: c: the records ran with build.type \"" + other_type + "\", the baseline with"));
    v = changed({"machine", "cores"}, Value(std::int64_t{999}));
    JAGE_CHECK(v.code == 2 && has_line(v, "bench: the baseline of m1 was measured on"));
    // a baseline written by another record version
    std::string text;
    JAGE_CHECK(jage::platform::read_text(dir.path() + "/m1.c.json", text));
    const std::size_t at_version = text.find("\"record_version\": 1");
    JAGE_CHECK(at_version != std::string::npos);
    text.replace(at_version, 19, "\"record_version\": 2");
    JAGE_CHECK(jage::platform::write_text(dir.path() + "/m1.c.json", text));
    v = core::compare_bench_records(gate(), dir.path(), "", records({10.2, 10.2, 10.2}), true);
    JAGE_CHECK(v.code == 2 && has_line(v, "bench: the baseline of c on m1 holds record version 2, the records are version 1"));
}

JAGE_TEST(bench_compare, an_improvement_is_stale_and_passes) {
    const jage::test::TempDir dir = baselines("bench-stale");
    const core::BenchVerdict v = core::compare_bench_records(gate(), dir.path(), "", records({8.0, 8.1, 7.9}), true);
    JAGE_CHECK(v.code == 0 && status(v) == "stale" && has_line(v, "stale c frame_ms.p50: 8 against the baseline 10.2"));
}

JAGE_TEST(bench_compare, a_limit_rule_fails_without_a_baseline) {
    const jage::test::TempDir dir = baselines("bench-limit");
    std::vector<core::BenchFile> r;
    for (const double x : {10.0, 10.0, 10.0}) r.push_back(record(x, "limited"));
    for (core::BenchFile& f : r) at(f.value, {"metrics", "frame_ms", "p99"}) = Value(150.0);
    const core::BenchVerdict v = core::compare_bench_records(gate(), dir.path(), "", r, true);
    JAGE_CHECK(v.code == 1 && has_line(v, "LIMIT limited frame_ms.p99: 150, threshold: at most 100"));
}

JAGE_TEST(bench_baseline, a_worse_baseline_is_refused_without_accept_and_written_with_it) {
    const jage::test::TempDir dir = baselines("bench-worse");
    core::BenchVerdict v = core::write_bench_baselines(gate(), dir.path(), "GAME-1193", false, records({12.0, 12.1, 12.2}));
    JAGE_CHECK(v.code == 1 && has_line(v, "bench: the new baseline of c on m1 is worse (c frame_ms.p50: 10.2 against 12.1); --accept-regression writes it with the ticket"));
    v = core::write_bench_baselines(gate(), dir.path(), "GAME-1193", true, records({12.0, 12.1, 12.2}));
    JAGE_CHECK(v.code == 0);
    std::string text;
    JAGE_CHECK(jage::platform::read_text(dir.path() + "/m1.c.json", text));
    Value b;
    core::json::ParseError pe;
    JAGE_CHECK(core::json::parse(text, b, pe));
    const Value& accepted = *b.find("accepted");
    JAGE_CHECK(accepted.as_array().size() == 1 && accepted.as_array()[0].find("metric")->as_string() == "frame_ms.p50" && accepted.as_array()[0].find("ticket")->as_string() == "GAME-1193");
    JAGE_CHECK(b.find("replaced")->find("metrics")->find("frame_ms.p50")->as_array().size() == 3 && b.find("replaced")->find("metrics")->find("frame_ms.p50")->as_array()[1].as_double() == 10.2);
    JAGE_CHECK(core::write_bench_baselines(gate(), dir.path(), "not a key", false, records({12.0, 12.1, 12.2})).code == 2);
}

JAGE_TEST(bench_baseline, an_exact_metric_that_differs_between_the_runs_is_refused) {
    const jage::test::TempDir dir("bench-exact-runs");
    std::vector<core::BenchFile> r = records({10.0, 10.0, 10.0});
    at(r[2].value, {"metrics", "counters", "draws", "p50"}) = Value(std::int64_t{62});
    const core::BenchVerdict v = core::write_bench_baselines(gate(), dir.path(), "GAME-1193", false, r);
    JAGE_CHECK(v.code == 1 && has_line(v, "bench: c counter.draws.p50 differs between the runs (61, 61, 62): it is not exact, give it a percent rule"));
}

JAGE_TEST(bench_baseline, check_finds_a_worsened_median_without_an_accepted_entry) {
    const jage::test::TempDir dir = baselines("bench-check");
    JAGE_CHECK(core::check_bench_data(gate(), dir.path(), {}).code == 0);
    JAGE_CHECK(core::write_bench_baselines(gate(), dir.path(), "GAME-1193", true, records({12.0, 12.1, 12.2})).code == 0);
    JAGE_CHECK(core::check_bench_data(gate(), dir.path(), {}).code == 0);
    // a hand edit that drops the accepted entry
    std::string text;
    JAGE_CHECK(jage::platform::read_text(dir.path() + "/m1.c.json", text));
    const std::size_t from = text.find("\"accepted\": [");
    JAGE_CHECK(from != std::string::npos);
    text = text.substr(0, from) + "\"accepted\": []\n}\n";
    JAGE_CHECK(jage::platform::write_text(dir.path() + "/m1.c.json", text));
    const core::BenchVerdict v = core::check_bench_data(gate(), dir.path(), {});
    JAGE_CHECK(v.code == 1 && has_line(v, dir.path() + "/m1.c.json frame_ms.p50: 10.2 against 12.1 is worse than the replaced baseline and no accepted entry names it"));
}

JAGE_TEST(bench_compare, the_gate_file_is_read_strictly_with_the_member_named) {
    const jage::test::TempDir dir = baselines("bench-strict");
    std::string text = kGate;
    const std::string percent = "\"percent\": 5,";
    text.replace(text.find(percent), percent.size(), "\"percentage\": 5,");
    Value g;
    core::json::ParseError pe;
    JAGE_CHECK(core::json::parse(text, g, pe));
    core::BenchVerdict v = core::compare_bench_records(g, dir.path(), "", records({10.2, 10.2, 10.2}), true);
    JAGE_CHECK(v.code == 2 && has_line(v, "bench: unknown member rules[3].percentage"));
    Value newer = gate();
    newer.as_object()[1].second = Value(std::int64_t{2});
    v = core::compare_bench_records(newer, dir.path(), "", records({10.2, 10.2, 10.2}), true);
    JAGE_CHECK(v.code == 2 && has_line(v, "bench: jage-bench-gate version 2, this binary reads version 1: use the jage of the file's commit"));
    Value late = gate();
    std::swap(late.as_object()[0], late.as_object()[1]);
    v = core::compare_bench_records(late, dir.path(), "", records({10.2, 10.2, 10.2}), true);
    JAGE_CHECK(v.code == 2 && has_line(v, "bench: not a jage-bench-gate document: format is not its first member"));
}

JAGE_TEST(bench_baseline, check_finds_a_file_of_no_machine_and_case_of_the_gate) {
    const jage::test::TempDir dir = baselines("bench-orphan");
    const std::vector<std::string> files{dir.path() + "/m1.c.json", dir.path() + "/m1.gone.json"};
    const core::BenchVerdict v = core::check_bench_data(gate(), dir.path(), files);
    JAGE_CHECK(v.code == 1 && has_line(v, dir.path() + "/m1.gone.json: belongs to no machine and case of the gate file"));
}

JAGE_TEST(bench, a_gated_run_takes_its_case_from_the_gate_and_refuses_an_option_beside_it) {
    const jage::test::TempDir dir("bench-gated");
    std::string text = kGate;
    const std::string calm = "\"calm\": {\"foreign_cpu_max\": 0.05, \"sample_ms\": 1000, \"hold_ms\": 3000, \"wait_s\": 600}";
    text.replace(text.find(calm), calm.size(), "\"calm\": {\"foreign_cpu_max\": 0.05, \"sample_ms\": 10, \"hold_ms\": 0, \"wait_s\": 0}");
    JAGE_CHECK(jage::platform::write_text(dir.path() + "/gate.json", text));
    const std::string gate_file = dir.path() + "/gate.json", out = dir.path() + "/c.json";
    JAGE_CHECK(code_of({"run", "--gate", gate_file, "--case", "c", "--steps", "5"}) == 2);
    JAGE_CHECK(code_of({"run", "--gate", gate_file, "--case", "none"}) == 2);
    JAGE_CHECK(code_of({"run", "--gate", gate_file, "--case", "c", "--machine", "m1", "--cpu-zones", "off", "--out", out}) == 0);
    std::string written;
    Value record;
    core::json::ParseError pe;
    JAGE_CHECK(jage::platform::read_text(out, written) && core::json::parse(written, record, pe));
    JAGE_CHECK(record.find("case")->as_string() == "c" && record.find("scene")->as_string() == "test/stepped" && num(record, {"run", "steps"}) == 10);
    JAGE_CHECK(code_of({"list", "--gate", gate_file, "--machine", "m1", "--json"}) == 0);
}

// ---- the review's findings, each with the test that failed before its fix

namespace {
jage::test::TempDir fresh(std::string_view tag) {
    return jage::test::TempDir(tag);
}
}  // namespace

JAGE_TEST(bench_baseline, a_baseline_that_baseline_accepts_passes_check_by_the_same_rule) {
    // old runs 100, 100, 120 (spread 20): 108 is worse by more than 5 % but not by twice the spread
    const jage::test::TempDir dir = fresh("bench-same-rule");
    JAGE_CHECK(core::write_bench_baselines(gate(), dir.path(), "GAME-1193", false, records({100, 100, 120})).code == 0);
    const core::BenchVerdict v = core::write_bench_baselines(gate(), dir.path(), "GAME-1193", false, records({108, 108, 108}));
    JAGE_CHECK(v.code == 0);
    JAGE_CHECK(core::check_bench_data(gate(), dir.path(), {}).code == 0);
}

JAGE_TEST(bench_baseline, a_metric_the_new_records_lack_is_a_regression_in_baseline_and_check) {
    const jage::test::TempDir dir = baselines("bench-lost");
    std::vector<core::BenchFile> lost = records({10.2, 10.2, 10.2});
    for (core::BenchFile& f : lost) at(f.value, {"metrics", "counters"}).as_object().clear();
    core::BenchVerdict v = core::write_bench_baselines(gate(), dir.path(), "GAME-1193", false, lost);
    JAGE_CHECK(v.code == 1 && has_line(v, "bench: the new baseline of c on m1 is worse (c counter.draws.p50: 61 against absent)"));
    v = core::compare_bench_records(gate(), dir.path(), "", lost, true);
    JAGE_CHECK(v.code == 1 && has_line(v, "REGRESSION c counter.draws.p50: in the baseline, in no record"));
    JAGE_CHECK(core::write_bench_baselines(gate(), dir.path(), "GAME-1193", true, lost).code == 0);
    JAGE_CHECK(core::check_bench_data(gate(), dir.path(), {}).code == 0);
    std::string text;
    JAGE_CHECK(jage::platform::read_text(dir.path() + "/m1.c.json", text));
    const std::size_t from = text.find("\"accepted\": [");
    JAGE_CHECK(from != std::string::npos);
    JAGE_CHECK(jage::platform::write_text(dir.path() + "/m1.c.json", text.substr(0, from) + "\"accepted\": []\n}\n"));
    v = core::check_bench_data(gate(), dir.path(), {});
    JAGE_CHECK(v.code == 1 && has_line(v, dir.path() + "/m1.c.json counter.draws.p50: 61 against absent is worse than the replaced baseline"));
}

JAGE_TEST(bench_baseline, a_refused_case_leaves_every_case_unwritten) {
    const jage::test::TempDir dir = baselines("bench-all-or-none");
    std::vector<core::BenchFile> r;
    for (const double x : {50.0, 50.1, 50.2}) r.push_back(record(x, "b"));
    for (const double x : {12.0, 12.1, 12.2}) r.push_back(record(x, "c"));
    JAGE_CHECK(core::write_bench_baselines(gate(), dir.path(), "GAME-1193", false, r).code == 1);
    JAGE_CHECK(!jage::platform::exists(dir.path() + "/m1.b.json"));
}

JAGE_TEST(bench_compare, one_record_given_twice_is_one_run) {
    const jage::test::TempDir dir = baselines("bench-twice");
    std::vector<core::BenchFile> r = records({10.2, 10.3});
    r.push_back(r[0]);
    core::BenchVerdict v = core::compare_bench_records(gate(), dir.path(), "", r, true);
    JAGE_CHECK(v.code == 2 && has_line(v, "bench: ") && v.lines[0].find("is named twice") != std::string::npos);
    r.back().path = "copy.json";
    v = core::compare_bench_records(gate(), dir.path(), "", r, true);
    JAGE_CHECK(v.code == 2 && v.lines[0].find("hold the same metrics: one run given twice") != std::string::npos);
    JAGE_CHECK(core::write_bench_baselines(gate(), fresh("bench-twice-baseline").path(), "GAME-1193", false, r).code == 2);
}

JAGE_TEST(bench_compare, every_records_hardware_is_compared_with_the_baseline) {
    const jage::test::TempDir dir = baselines("bench-hardware");
    std::vector<core::BenchFile> r = records({10.2, 10.2, 10.2});
    for (std::size_t i = 1; i < r.size(); ++i) at(r[i].value, {"machine", "cores"}) = Value(std::int64_t{999});
    JAGE_CHECK(core::compare_bench_records(gate(), dir.path(), "", r, true).code == 2);
}

JAGE_TEST(bench_compare, a_limit_on_a_time_is_reported_when_timing_is_not_asserted) {
    const jage::test::TempDir dir = baselines("bench-limit-time");
    std::vector<core::BenchFile> r;
    for (const double x : {10.0, 10.0, 10.0}) r.push_back(record(x, "limited"));
    for (core::BenchFile& f : r) at(f.value, {"metrics", "frame_ms", "p99"}) = Value(150.0);
    const core::BenchVerdict v = core::compare_bench_records(gate(), dir.path(), "", r, false);
    JAGE_CHECK(v.code == 0 && has_line(v, "reported (JAGE_TIMING_ASSERT=0) LIMIT limited frame_ms.p99: 150, threshold: at most 100"));
}

JAGE_TEST(bench_record, a_thermal_surface_or_load_text_outside_its_set_is_refused) {
    std::string error;
    Value r = run("test/stepped");
    at(r, {"conditions", "thermal_after"}) = Value("lukewarm");
    JAGE_CHECK(!core::validate_bench_record(r, error) && error == "conditions.thermal_after is lukewarm, not one of unknown, nominal, light, moderate, severe, critical");
    r = run("test/stepped");
    at(r, {"run", "surface"}) = Value("headless");
    JAGE_CHECK(!core::validate_bench_record(r, error) && error.starts_with("run.surface is headless, not one of"));
    r = run("test/stepped");
    at(r, {"metrics", "load_from"}) = Value("disk");
    JAGE_CHECK(!core::validate_bench_record(r, error) && error.starts_with("metrics.load_from is disk"));
    r = run("test/stepped");
    at(r, {"metrics", "gpu_passes"}).as_array()[1].as_object().emplace_back("extra", Value(1));
    JAGE_CHECK(!core::validate_bench_record(r, error) && error == "unknown member metrics.gpu_passes[1].extra");
}

JAGE_TEST(bench_record, a_pass_on_the_reporting_thread_and_a_counter_on_the_stepping_thread_write_apart) {
    core::BenchSetup setup;
    setup.steps = 64;
    setup.warmup = 0;
    setup.cpu_zones = false;
    core::BenchSession s(setup);
    static constexpr std::string_view kPasses[] = {"p0", "p1", "p2", "p3", "p4", "p5", "p6", "p7"};
    static constexpr std::string_view kCounters[] = {"c0", "c1", "c2", "c3", "c4", "c5", "c6", "c7"};
    std::atomic<bool> go{false};
    jage::test::Thread reporter([&] {
        while (!go.load()) {}
        for (std::uint64_t k = 0; k < 64; ++k) s.gpu_pass(k, kPasses[k % 8], 1000);
    });
    go.store(true);
    std::uint64_t k = 0;
    while (s.begin_step()) {
        s.end_step();
        s.counter(kCounters[k++ % 8], 1);
    }
    reporter.join();
    s.backend("test", "gpu", true, core::BenchSession::Surface::None);
    Value record;
    std::string error;
    JAGE_CHECK(s.finish(record, error));
    const std::int64_t bytes = static_cast<std::int64_t>(16 * 64 * sizeof(std::int64_t));
    JAGE_CHECK(num(record, {"conditions", "session_bytes"}) >= static_cast<double>(bytes));
    JAGE_CHECK(record.find("metrics")->find("gpu_passes")->as_array().size() == 8 && record.find("metrics")->find("counters")->as_object().size() == 8);
}

namespace {
// a machine source whose other processes use a fixed share of the cores: each read adds a second of all cores
std::int64_t g_ticks = 0;
double g_foreign = 0;
core::CpuTimes ticking_cpu() noexcept {
    g_ticks += 1'000'000'000;
    return core::CpuTimes{0, static_cast<std::int64_t>(static_cast<double>(g_ticks) * g_foreign), g_ticks, true};
}
core::ThermalState nominal() noexcept { return core::ThermalState::Nominal; }
}  // namespace

JAGE_TEST(bench, the_calm_wait_ends_not_measured_on_a_busy_machine_and_starts_on_a_calm_one) {
    const core::MachineSource* installed = core::machine_source();
    const core::MachineSource source{&injected_facts, &ticking_cpu, &nominal, nullptr, nullptr};
    core::set_machine_source(&source);
    const core::BenchCalm calm{0.05, 10, 30, 1};
    std::string why, note;
    g_foreign = 0.5;
    JAGE_CHECK(!core::wait_bench_calm(calm, why, note) && why.starts_with("not measured: other processes use 50 % of 4 cores after "));
    g_foreign = 0.01;
    why.clear();
    JAGE_CHECK(core::wait_bench_calm(calm, why, note) && why.empty() && note.empty());
    const core::MachineSource blind{&injected_facts, nullptr, nullptr, nullptr, nullptr};
    core::set_machine_source(&blind);
    JAGE_CHECK(core::wait_bench_calm(calm, why, note) && note == "the thermal state is unknown here; the CPU times are unknown here: only the measuring lock guards the run");
    core::set_machine_source(installed);
}

JAGE_TEST(bench, the_steps_of_a_run_are_bounded_with_a_usage_error) {
    JAGE_CHECK(code_of({"run", "test/stepped", "--steps", "999999999"}) == 2);
    JAGE_CHECK(code_of({"run", "test/stepped", "--steps", "10", "--warmup", "999999999"}) == 2);
    core::BenchSetup setup;
    std::string error;
    core::BenchOptions o;
    o.steps = static_cast<std::uint32_t>(core::kBenchMaxSteps);
    o.warmup = 1;
    JAGE_CHECK(!core::make_bench_setup(*core::find_bench_scene("test/stepped"), o, setup, error) && error == "warm-up and measured steps together are at most 1000000");
}

JAGE_TEST(bench_record, device_bytes_is_present_exactly_when_the_scene_measured_it) {
    const auto run_fn = [](core::BenchFn fn) {
        const core::BenchScene s{.name = "test/mem", .subsystem = "core", .product = "engine", .summary = "", .steps = 2, .warmup = 0, .run = fn};
        core::BenchOptions o;
        o.cpu_zones = false;
        o.machine = "m1";
        Value rec;
        std::string error;
        JAGE_CHECK(core::run_bench_scene(s, o, rec, error) == core::BenchOutcome::Ran);
        return rec;
    };
    const auto not_reported_fn = [](core::BenchSession& s, const void*, std::string&) {
        s.backend("vulkan", "test GPU", false, core::BenchSession::Surface::Offscreen);
        while (s.begin_step()) s.end_step();
        return core::BenchOutcome::Ran;
    };
    const auto measured_fn = [](core::BenchSession& s, const void*, std::string&) {
        s.backend("metal", "test GPU", true, core::BenchSession::Surface::Offscreen);
        while (s.begin_step()) s.end_step();
        s.memory(1000);
        return core::BenchOutcome::Ran;
    };
    const auto no_device_fn = [](core::BenchSession& s, const void*, std::string&) {
        while (s.begin_step()) s.end_step();
        return core::BenchOutcome::Ran;
    };
    std::string error;
    const Value nr = run_fn(not_reported_fn);
    JAGE_CHECK(nr.find("conditions")->find("device_memory") != nullptr && nr.find("conditions")->find("device_memory")->as_string() == "not_reported");
    JAGE_CHECK(nr.find("metrics")->find("memory")->find("device_bytes") == nullptr);
    JAGE_CHECK(core::validate_bench_record(nr, error));

    const Value ms = run_fn(measured_fn);
    JAGE_CHECK(ms.find("conditions")->find("device_memory") != nullptr && ms.find("conditions")->find("device_memory")->as_string() == "measured");
    JAGE_CHECK(ms.find("metrics")->find("memory")->find("device_bytes") != nullptr && ms.find("metrics")->find("memory")->find("device_bytes")->as_int() == 1000);
    JAGE_CHECK(core::validate_bench_record(ms, error));

    const Value nd = run_fn(no_device_fn);
    JAGE_CHECK(nd.find("conditions")->find("device_memory") != nullptr && nd.find("conditions")->find("device_memory")->as_string() == "no_device");
    JAGE_CHECK(nd.find("metrics")->find("memory")->find("device_bytes") == nullptr);
    JAGE_CHECK(core::validate_bench_record(nd, error));

    Value bad_measured = ms;
    auto& m_obj = at(bad_measured, {"metrics", "memory"}).as_object();
    m_obj.erase(std::remove_if(m_obj.begin(), m_obj.end(), [](const auto& kv) { return kv.first == "device_bytes"; }), m_obj.end());
    JAGE_CHECK(!core::validate_bench_record(bad_measured, error) && error == "metrics.memory.device_bytes is present exactly when conditions.device_memory is measured");

    Value bad_nr = nr;
    at(bad_nr, {"metrics", "memory"}).as_object().emplace_back("device_bytes", Value(std::int64_t{0}));
    JAGE_CHECK(!core::validate_bench_record(bad_nr, error) && error == "metrics.memory.device_bytes is present exactly when conditions.device_memory is measured");
}

JAGE_TEST(bench_record, the_summary_line_says_not_measured_for_what_is_absent) {
    const core::BenchScene s{.name = "test/absent", .subsystem = "core", .product = "engine", .summary = "", .steps = 2, .warmup = 0,
                             .run = [](core::BenchSession& sess, const void*, std::string&) {
                                 while (sess.begin_step()) sess.end_step();
                                 return core::BenchOutcome::Ran;
                             }};
    core::BenchOptions o;
    o.cpu_zones = false;
    o.machine = "m1";
    Value rec;
    std::string error;
    JAGE_CHECK(core::run_bench_scene(s, o, rec, error) == core::BenchOutcome::Ran);
    const std::string line = core::bench_summary_line(rec);
    JAGE_CHECK(line.find("GPU p50 not measured") != std::string::npos);
    JAGE_CHECK(line.find("device memory not measured") != std::string::npos);
    const Value full = run("test/stepped");
    const std::string full_line = core::bench_summary_line(full);
    JAGE_CHECK(full_line.find("GPU p50 2.000 ms") != std::string::npos);
    JAGE_CHECK(full_line.find("device memory 0.0 MiB") != std::string::npos);
}

JAGE_TEST(bench_record, a_run_restores_the_profilers_recording_state) {
    const bool prev_always = core::profiler_always();
    core::set_profiler_always(true);
    const std::uint32_t before = core::profiler_consumers();
    const core::BenchScene* s = core::find_bench_scene("test/stepped");
    JAGE_CHECK(s != nullptr);
    core::BenchOptions o;
    o.clock = &stepped_clock;
    o.machine = "m1";
    o.cpu_zones = false;
    Value rec;
    std::string error;
    g_ns = 0;
    JAGE_CHECK(core::run_bench_scene(*s, o, rec, error) == core::BenchOutcome::Ran);
    JAGE_CHECK(core::profiler_always() && core::profiler_consumers() == before);
    o.cpu_zones = true;
    g_ns = 0;
    JAGE_CHECK(core::run_bench_scene(*s, o, rec, error) == core::BenchOutcome::Ran);
    JAGE_CHECK(core::profiler_consumers() == before);
    core::set_profiler_always(prev_always);
}

JAGE_TEST(bench, a_scene_names_its_default_tier_and_a_default_outside_its_tiers_is_refused) {
    static constexpr std::string_view kOrdered[] = {"low", "medium", "high"};
    core::BenchSetup setup;
    std::string error;
    core::BenchOptions o;
    const core::BenchScene ok{.name = "test/default-tier", .subsystem = "core", .product = "engine", .summary = "", .steps = 2, .tiers = kOrdered, .default_tier = "high", .run = &stepped};
    JAGE_CHECK(core::make_bench_setup(ok, o, setup, error) && setup.tier == "high");
    const core::BenchScene outside{.name = "test/bad-default", .subsystem = "core", .product = "engine", .summary = "", .steps = 2, .tiers = kOrdered, .default_tier = "ultra", .run = &stepped};
    JAGE_CHECK(!core::make_bench_setup(outside, o, setup, error) && error == "test/bad-default registers the default tier ultra, which is not one of its tiers");
    const core::BenchScene empty_default{.name = "test/empty-default", .subsystem = "core", .product = "engine", .summary = "", .steps = 2, .tiers = kOrdered, .default_tier = "", .run = &stepped};
    JAGE_CHECK(!core::make_bench_setup(empty_default, o, setup, error) && error == "test/empty-default registers the default tier , which is not one of its tiers");
    const core::BenchScene extra_default{.name = "test/extra-default", .subsystem = "core", .product = "engine", .summary = "", .steps = 2, .tiers = {}, .default_tier = "high", .run = &stepped};
    JAGE_CHECK(!core::make_bench_setup(extra_default, o, setup, error) && error == "test/extra-default registers the default tier high, which is not one of its tiers");
}

JAGE_TEST(bench_record, one_slow_step_names_its_exclusive_work_and_keeps_both_neighbours) {
    const auto run_once = [] {
        g_ns = 0;
        core::BenchSetup setup;
        setup.clock = &stepped_clock;
        setup.steps = 9;
        setup.warmup = 1;
        setup.long_frames = true;
        core::BenchSession session(setup);
        const core::ZoneCpuScope cpu(+[]() noexcept { return g_ns; });
        while (session.begin_step()) {
            g_ns += 100;
            if (session.step() == 0) g_ns += 1000;
            if (session.step() == 4) {
                const core::ScopedZone parent("update", "player");
                const core::ScopedZone work("build tiles", "scene");
                g_ns += 220;
                const auto request = core::LongFrames::request("hill");
                if (request) {
                    request->meshes = 2;
                    request->materials = 3;
                    request->textures = 4;
                    request->known.store(true);
                }
            }
            session.end_step();
        }
        Value record;
        std::string error;
        JAGE_CHECK(session.finish(record, error));
        return record;
    };
    Value first = run_once(), again = run_once();
    const auto& result = at(first, {"facts", "long_frames"});
    JAGE_CHECK(core::json::write(result) == core::json::write(at(again, {"facts", "long_frames"})));
    JAGE_CHECK(num(result, {"over_1_5"}) == 1 && num(result, {"over_2"}) == 1);
    const auto& rows = result.find("frames")->as_array();
    JAGE_CHECK(rows.size() == 1);
    if (rows.empty()) return;
    const auto& row = rows.front();
    JAGE_CHECK(num(row, {"frame"}) == 4 && row.find("cause")->as_string() == "build tiles");
    JAGE_CHECK(num(row, {"before_ms"}) == num(result, {"median_ms"}) && num(row, {"after_ms"}) == num(result, {"median_ms"}));
    JAGE_CHECK(row.find("zones")->as_array().size() == 1 && num(row, {"loads"}) == 1);
    const auto& requests = row.find("requests")->as_array();
    JAGE_CHECK(requests.size() == 1 && num(requests[0], {"meshes"}) == 2 && num(requests[0], {"materials"}) == 3 && num(requests[0], {"textures"}) == 4);
}

JAGE_TEST(bench_record, attribution_distinguishes_game_display_gpu_and_unexplained_time_and_caps_details) {
    g_ns = 0;
    const core::ZoneCpuScope cpu(+[]() noexcept { return g_ns; });
    core::LongFrames frames;
    for (unsigned i = 0; i < 50; ++i) {
        frames.begin(i);
        auto* work = core::LongFrames::current();
        if (i == 49) {
            const core::ScopedZone zone("short", "scene");
            g_ns += 10;
        }
        if (i == 48) {
            const core::ScopedZone zone("Move", "script");
            g_ns += 120;
        }
        if (i == 48) {
            const core::ScopedZone zone("Read input", "game");
            g_ns += 40;
        }
        if (i == 47) work->present = 160;
        if (i >= 26 && i <= 46) work->gpu = 160;
        frames.end(i < 25 ? 100 : i == 25 ? 150 : 200 + i);
    }
    const auto report = frames.report();
    JAGE_CHECK(num(report, {"over_1_5"}) == 24 && num(report, {"over_2"}) == 24 && report.find("cause")->as_string() == "gpu");
    const auto& rows = report.find("frames")->as_array();
    JAGE_CHECK(rows.size() == 20);
    if (rows.size() != 20) return;
    JAGE_CHECK(num(rows.front(), {"frame"}) == 49 && num(rows.back(), {"frame"}) == 30);
    JAGE_CHECK(rows[0].find("cause")->as_string() == "unnamed" && num(rows[0], {"uncovered_ms"}) > 0 && rows[0].find("after_ms")->is_null());
    JAGE_CHECK(rows[1].find("cause")->as_string() == "game code" && rows[1].find("system")->as_string() == "Move");
    JAGE_CHECK(rows[1].find("zones")->as_array().size() == 1 && num(rows[1].find("zones")->as_array().front(), {"ms"}) == 0.00016);
    JAGE_CHECK(rows[2].find("cause")->as_string() == "present" && rows[3].find("cause")->as_string() == "gpu");
}

JAGE_TEST(bench_record, ordinary_work_below_the_display_limit_does_not_take_credit_for_a_gpu_wait) {
    g_ns = 0;
    const core::ZoneCpuScope cpu(+[]() noexcept { return g_ns; });
    core::LongFrames frames;
    for (unsigned i = 0; i < 3; ++i) {
        frames.begin(i);
        for (const char* name : {"a", "b", "c", "d", "e", "f"}) {
            const core::ScopedZone zone(name, "scene");
            g_ns += 10;
        }
        {
            const core::ScopedZone zone("seventh", "scene");
            g_ns += i == 2 ? 23 : 9;
        }
        if (i == 2) core::LongFrames::current()->gpu = 21;
        frames.end(i == 2 ? 104 : 69);
    }
    const auto report = frames.report();
    const auto& rows = report.find("frames")->as_array();
    JAGE_CHECK(rows.size() == 1 && rows.front().find("zones")->as_array().size() == 6);
    JAGE_CHECK(report.find("cause")->as_string() == "gpu");
    JAGE_CHECK(!rows.empty() && num(rows.front(), {"uncovered_ms"}) == 0);
}

JAGE_TEST(bench_record, the_order_includes_a_game_system_beyond_the_twenty_retained_rows) {
    g_ns = 0;
    const core::ZoneCpuScope cpu(+[]() noexcept { return g_ns; });
    const auto order_of = [](std::string_view system) {
        core::LongFrames frames;
        for (unsigned i = 0; i < 45; ++i) {
            frames.begin(i);
            if (i == 24 && !system.empty()) {
                const core::ScopedZone zone(system, "script");
                g_ns += 100;
            }
            if (i > 24) core::LongFrames::current()->gpu = 200;
            frames.end(i > 24 ? 300 : i == 24 && !system.empty() ? 200 : 100);
        }
        const auto report = frames.report();
        JAGE_CHECK(report.find("frames")->as_array().size() == 20);
        JAGE_CHECK(num(report, {"over_1_5"}) == (system.empty() ? 20 : 21));
        const auto* order = report.find("cause_order");
        JAGE_CHECK(order && !order->as_string().empty());
        return order ? order->as_string() : std::string{};
    };
    const auto first = order_of("Move");
    JAGE_CHECK(first == order_of("Move"));
    JAGE_CHECK(first != order_of("Input") && first != order_of(""));
}
